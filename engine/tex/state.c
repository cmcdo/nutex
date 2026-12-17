#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "tex.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* Below this a zeroed array is calloc's: it spans few pages. */
enum { ZEROED_LAZY_MIN_BYTES = 64 * 1024 };

/* calloc leaves the pages of a large block untouched only when the block is fresh memory from the system; one it finds among the free
 * blocks of its heap it fills with zeros, every page. In a process that has run a cold build its heap is mostly such free blocks (a
 * repack's load, roadmap 5.88, made its format tables and cell arrays there: 30 MB more resident than a reload at 10,341 pages). So
 * the block is taken with malloc, the parts of its first and last pages zeroed, and its whole pages given back to the system, which
 * maps zeros there when they are first touched (MADV_DONTNEED on private anonymous memory). */
void *zeroed_lazy(size_t count, size_t element_size) {
    if (count == 0 || element_size == 0) {
        return xcalloc(1, 1);
    }
    if (count > SIZE_MAX / element_size) {
        xalloc_failed();
    }
    size_t bytes = count * element_size;
    if (bytes < ZEROED_LAZY_MIN_BYTES) {
        return xcalloc(count, element_size);
    }
    long page_bytes = sysconf(_SC_PAGESIZE);
    if (page_bytes <= 0) {
        fprintf(stderr, "NuTeX: the page size is not known: %s\n", strerror(errno));
        return xcalloc(count, element_size);
    }
    uint8_t *block = xmalloc(bytes);
    uintptr_t start = (uintptr_t)block;
    uintptr_t end = start + bytes;
    uintptr_t page_mask = (uintptr_t)page_bytes - 1;
    uintptr_t first = (start + page_mask) & ~page_mask;
    uintptr_t last = end & ~page_mask;
    if (first >= last) {
        memset(block, 0, bytes);
        return block;
    }
    memset(block, 0, first - start);
    memset((void *)last, 0, end - last);
    if (madvise((void *)first, last - first, MADV_DONTNEED) != 0) {
        /* (the pages are written with zeros instead: the array is as asked, only resident) */
        fprintf(stderr, "NuTeX: giving back the pages of a new zeroed array: %s\n", strerror(errno));
        memset((void *)first, 0, last - first);
    }
    return block;
}

enum { GIVE_PAGE = 4096 };

static bool page_is_zero(const uint8_t *page) {
    static const uint8_t zeros[GIVE_PAGE];
    return memcmp(page, zeros, GIVE_PAGE) == 0;
}

/* A copy of `old_count` elements of `old` at the start of a zeroed array of `new_count`; `old` is freed. */
static void *grow_zeroed(void *old, size_t old_count, size_t new_count, size_t element_size) {
    void *fresh = zeroed_lazy(new_count, element_size);
    /* A dense copy would fault every unused cell and recorder stamp into RAM.
     * The new array already reads as zero, so only copy blocks containing state. */
    size_t bytes = old_count * element_size;
    size_t at = 0;
    if (bytes >= ZEROED_LAZY_MIN_BYTES) {
        while (bytes - at >= GIVE_PAGE) {
            if (!page_is_zero((const uint8_t *)old + at)) {
                memcpy((uint8_t *)fresh + at, (const uint8_t *)old + at, GIVE_PAGE);
            }
            at += GIVE_PAGE;
        }
    }
    if (at < bytes) {
        memcpy((uint8_t *)fresh + at, (const uint8_t *)old + at, bytes - at);
    }
    free(old);
    return fresh;
}

/* The arrays of a region are allocated zeroed and the new cells are not written unless the region's default is not zero. A large
 * zeroed allocation (zeroed_lazy) has pages that take no room until they are touched, and most cells of the big
 * regions are never touched in a document: the \fontdimen arena that expl3's integer arrays live in has 580,000 cells in the
 * LaTeX format, the per-font tables 131,072 each, and their level and stamp arrays are only written for cells a document
 * assigns or reads (roadmap 5.26). Filling them cost a page fault per 4 KB, a third of the time of loading the format. */
void region_grow(Region *region, size_t needed) {
    size_t old_size = region->size;
    if (needed <= old_size) {
        return;
    }
    size_t capacity = old_size;
    if (capacity == 0) {
        capacity = 256;
    }
    while (capacity < needed) {
        capacity *= 2;
    }
    region->data = grow_zeroed(region->data, old_size, capacity, sizeof(Value));
    region->level = grow_zeroed(region->level, old_size, capacity, sizeof(uint32_t));
    region->rstamp = grow_zeroed(region->rstamp, old_size, capacity, sizeof(uint32_t));
    region->wstamp = grow_zeroed(region->wstamp, old_size, capacity, sizeof(uint32_t));
    region->kstamp = grow_zeroed(region->kstamp, old_size, capacity, sizeof(uint32_t));
    region->sstamp = grow_zeroed(region->sstamp, old_size, capacity, sizeof(uint32_t));
    if (region->deflt != 0) {
        for (size_t i = old_size; i < capacity; ++i) {
            region->data[i] = region->deflt;
        }
    }
    region->size = capacity;
}

/* ---- the pages of the cell arrays given back between builds (roadmap 5.86) ---- */

/* Pages [lo, hi) of a live array given back: they read as zeros afterwards, as they did when the array was made (calloc). */
static bool pages_give_back(uintptr_t lo, uintptr_t hi) {
    if (hi <= lo) {
        return true;
    }
    if (madvise((void *)lo, hi - lo, MADV_DONTNEED) != 0) {
        fprintf(stderr, "NuTeX: giving back the pages of a cell array: %s\n", strerror(errno));
        return false;
    }
    return true;
}

/* One step of giving back the memory of region `region`'s array `array` (REGION_ARRAY_DATA, _LEVEL: the whole pages that hold only
 * zeros, the value of a cell never written; REGION_ARRAY_RSTAMP to _SSTAMP: every whole page, the stamps being the recorder's
 * bookkeeping inside one segment, where any stamp but the running serial means "not yet", as zero does: record.c, serial_bump) from
 * element `at`, at most `max_pages` pages. Returns the element to go on from; region->size when the array is done. Between builds
 * only. */
size_t region_give_back(Region *region, int array, size_t at, size_t max_pages) {
    uint8_t *base = NULL;
    size_t element = sizeof(uint32_t);
    bool zero_pages_only = false;
    switch (array) {
    case REGION_ARRAY_DATA:
        base = (uint8_t *)region->data;
        element = sizeof(Value);
        zero_pages_only = true;
        break;
    case REGION_ARRAY_LEVEL:
        base = (uint8_t *)region->level;
        zero_pages_only = true;
        break;
    case REGION_ARRAY_RSTAMP:
        base = (uint8_t *)region->rstamp;
        break;
    case REGION_ARRAY_WSTAMP:
        base = (uint8_t *)region->wstamp;
        break;
    case REGION_ARRAY_KSTAMP:
        base = (uint8_t *)region->kstamp;
        break;
    case REGION_ARRAY_SSTAMP:
        base = (uint8_t *)region->sstamp;
        break;
    case REGION_ARRAY_COUNT:
        return region->size;
    }
    if (base == NULL || at >= region->size) {
        return region->size;
    }
    uintptr_t start = (uintptr_t)(base + at * element);
    uintptr_t end = (uintptr_t)(base + region->size * element);
    uintptr_t first = (start + GIVE_PAGE - 1) & ~(uintptr_t)(GIVE_PAGE - 1);
    uintptr_t last = end & ~(uintptr_t)(GIVE_PAGE - 1);
    if (first >= last) {
        return region->size;
    }
    uintptr_t stop = last;
    if ((last - first) / GIVE_PAGE > max_pages) {
        stop = first + max_pages * GIVE_PAGE;
    }
    if (!zero_pages_only) {
        if (!pages_give_back(first, stop)) {
            return region->size;
        }
    } else {
        uintptr_t run = 0;                  /* (the first page of a run of zero pages, 0: none) */
        for (uintptr_t page = first; page < stop; page += GIVE_PAGE) {
            bool zero = page_is_zero((const uint8_t *)page);
            if (zero && run == 0) {
                run = page;
            }
            if (!zero && run != 0) {
                if (!pages_give_back(run, page)) {
                    return region->size;
                }
                run = 0;
            }
        }
        if (run != 0 && !pages_give_back(run, stop)) {
            return region->size;
        }
    }
    if (stop == last) {
        return region->size;
    }
    return (stop - (uintptr_t)base) / element;
}

void cell_init_raw(TexState *s, Cell cell, Value value) {
    Region *region = &s->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index >= region->size) region_grow(region, index + 1);
    region->data[index] = value;
}

Value cell_peek(const TexState *s, Cell cell) {
    const Region *region = &s->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    return index < region->size ? region->data[index] : region->deflt;
}

/* ---- pooled scratch buffers ---- */

TokBuf *tb_new(TexState *s) {
    if (s->free_tok_len) return s->free_tok[--s->free_tok_len];
    TokBuf *b = xcalloc(1, sizeof *b);
    s->pool_tok = xrealloc(s->pool_tok, (s->pool_tok_len + 1) * sizeof *s->pool_tok);
    s->pool_tok[s->pool_tok_len++] = b;
    return b;
}

void tb_free(TexState *s, TokBuf *b) {
    b->length = 0;
    if (b->capacity > 4096) tokbuf_free(b);          /* do not keep huge buffers around */
    s->free_tok = xgrow(s->free_tok, &s->free_tok_cap, s->free_tok_len + 1, sizeof *s->free_tok, 16);
    s->free_tok[s->free_tok_len++] = b;
}

/* String buffers work like the token buffers above: every buffer ever handed out stays in `pool_str` (so that state_free frees
 * what a fatal error left behind), and a returned one is kept for reuse with its bytes unless it grew past SB_KEEP_BYTES. The
 * pool holds at most as many buffers as were ever in use at once. */
#define SB_KEEP_BYTES 4096

StrBuf *sb_new(TexState *s) {
    if (s->free_str_len > 0) {
        s->free_str_len -= 1;
        return s->free_str[s->free_str_len];
    }
    StrBuf *b = xcalloc(1, sizeof *b);
    if (s->pool_str_len == s->pool_str_cap) {
        size_t capacity = 16;
        if (s->pool_str_cap > 0) {
            capacity = s->pool_str_cap * 2;
        }
        s->pool_str = xrealloc(s->pool_str, capacity * sizeof *s->pool_str);
        s->free_str = xrealloc(s->free_str, capacity * sizeof *s->free_str);
        s->pool_str_cap = capacity;
    }
    s->pool_str[s->pool_str_len] = b;
    s->pool_str_len += 1;
    return b;
}

void sb_free(TexState *s, StrBuf *b) {
    b->length = 0;
    if (b->capacity > SB_KEEP_BYTES) {
        strbuf_free(b);
    }
    /* (free_str has room: it was grown with pool_str, and only buffers of the pool come back) */
    s->free_str[s->free_str_len] = b;
    s->free_str_len += 1;
}

/* ---- hash-consed token lists, boxes and glue specifications ---- */

/* An entry is a token list or a box; both are interned and counted the same way. */
static uint32_t entry_hash(const TokTable *t, size_t i) {
    return t->lists[i] ? toklist_hash(t->lists[i]) : node_hash(t->boxes[i]);
}
static bool entry_live(const TokTable *t, size_t i) { return t->lists[i] != NULL || t->boxes[i] != NULL; }
static size_t entry_tokens(const TokTable *t, size_t i) { return t->lists[i] ? t->lists[i]->length : 0; }

static void toktab_rehash(TokTable *t, size_t slot_capacity) {
    free(t->slots);
    t->slot_capacity = slot_capacity;
    t->slots = xcalloc(slot_capacity, sizeof *t->slots);
    for (size_t i = 1; i < t->count; ++i) {
        if (!entry_live(t, i)) continue;                /* a released index */
        size_t slot = entry_hash(t, i) & (slot_capacity - 1);
        while (t->slots[slot]) slot = (slot + 1) & (slot_capacity - 1);
        t->slots[slot] = (uint32_t)i;
    }
}

static uint32_t entry_alloc(TokTable *t) {
    uint32_t index;
    if (t->free_count) index = t->free_list[--t->free_count];
    else {
        if (t->count == t->capacity) {
            t->capacity *= 2;
            t->lists = xrealloc(t->lists, t->capacity * sizeof *t->lists);
            t->boxes = xrealloc(t->boxes, t->capacity * sizeof *t->boxes);
            t->refs = xrealloc(t->refs, t->capacity * sizeof *t->refs);
            t->rrefs = xrealloc(t->rrefs, t->capacity * sizeof *t->rrefs);
        }
        index = (uint32_t)t->count++;
    }
    return index;
}

/* Interns a box by structure: equal boxes share one entry, so a register holds a value. */
uint32_t box_intern(TexState *s, Node *owned) {
    TokTable *t = &s->toktab;
    size_t mask = t->slot_capacity - 1, slot = node_hash(owned) & mask;
    while (t->slots[slot]) {
        Node *other = t->boxes[t->slots[slot]];
        if (other && node_equal(owned, other)) { uint32_t index = t->slots[slot]; node_release(owned); return index; }
        slot = (slot + 1) & mask;
    }
    uint32_t index = entry_alloc(t);
    t->lists[index] = NULL;
    t->boxes[index] = owned;
    t->refs[index] = 0;
    t->rrefs[index] = 0;
    t->slots[slot] = index;
    if (t->count * 2 > t->slot_capacity) toktab_rehash(t, t->slot_capacity * 2);
    return index;
}

uint32_t toktab_intern(TexState *s, TokList *owned) {
    TokTable *t = &s->toktab;
    if (owned->length == 0) { toklist_release(owned); return 0; }
    size_t mask = t->slot_capacity - 1, slot = toklist_hash(owned) & mask;
    while (t->slots[slot]) {
        TokList *other = t->lists[t->slots[slot]];
        if (other && toklist_equal(owned, other)) { uint32_t index = t->slots[slot]; toklist_release(owned); return index; }
        slot = (slot + 1) & mask;
    }
    uint32_t index = entry_alloc(t);
    t->lists[index] = owned;
    t->boxes[index] = NULL;
    t->refs[index] = 0;
    t->rrefs[index] = 0;
    t->tokens += owned->length;
    t->slots[slot] = index;
    /* count is the high-water mark of indices, so it bounds the live entries */
    if (t->count * 2 > t->slot_capacity) toktab_rehash(t, t->slot_capacity * 2);
    return index;
}

TokList *toktab_get(TexState *s, uint32_t index) { return s->toktab.lists[index]; }

void toktab_retain(TexState *s, uint32_t index) {
    if (!index) return;
    TokTable *t = &s->toktab;
    if (++t->refs[index] == 1 && t->rrefs[index]) t->rec_only -= entry_tokens(t, index);
}

/* Removes a list from the table: linear probing with backward-shift deletion, so lookups
 * need no tombstones. */
static void toktab_remove(TexState *s, uint32_t index) {
    TokTable *t = &s->toktab;
    TokList *list = t->lists[index];
    Node *box = t->boxes[index];
    size_t mask = t->slot_capacity - 1, hole = entry_hash(t, index) & mask;
    while (t->slots[hole] != index) hole = (hole + 1) & mask;
    for (size_t next = (hole + 1) & mask; t->slots[next]; next = (next + 1) & mask) {
        size_t home = entry_hash(t, t->slots[next]) & mask;
        /* move the entry back if its home position is not inside (hole, next] */
        bool stays = hole <= next ? (home > hole && home <= next) : (home > hole || home <= next);
        if (!stays) { t->slots[hole] = t->slots[next]; hole = next; }
    }
    t->slots[hole] = 0;
    t->tokens -= entry_tokens(t, index);
    t->lists[index] = NULL;
    t->boxes[index] = NULL;
    if (list) toklist_release(list);
    if (box) node_release(box);
    t->free_list = xgrow(t->free_list, &t->free_capacity, t->free_count + 1, sizeof *t->free_list, 64);
    t->free_list[t->free_count++] = index;
}

void toktab_release(TexState *s, uint32_t index) {
    if (!index) return;
    TokTable *t = &s->toktab;
    if (--t->refs[index] != 0) return;
    if (t->rrefs[index]) t->rec_only += entry_tokens(t, index);
    else toktab_remove(s, index);
}

void toktab_rec_retain(TexState *s, uint32_t index) {
    if (!index) return;
    TokTable *t = &s->toktab;
    if (++t->rrefs[index] == 1 && t->refs[index] == 0) t->rec_only += entry_tokens(t, index);
}

void toktab_rec_release(TexState *s, uint32_t index) {
    if (!index) return;
    TokTable *t = &s->toktab;
    if (--t->rrefs[index] != 0 || t->refs[index] != 0) return;
    t->rec_only -= entry_tokens(t, index);
    toktab_remove(s, index);
}

void toktab_drop_unheld(TexState *s, uint32_t index) {
    if (index && s->toktab.refs[index] == 0 && s->toktab.rrefs[index] == 0) toktab_remove(s, index);
}

void toktab_check(TexState *s) {
    TokTable *t = &s->toktab;
    uint32_t *seen = xcalloc(t->count, sizeof *seen), *seen_rec = xcalloc(t->count, sizeof *seen_rec);
    for (int r = 0; r < REGION_COUNT_; ++r) {
        const Region *region = &s->regions[r];
        if (!region->holds_toks) continue;
        size_t limit = region->size;
        if (r == REGION_PSEUDO && limit > PS_CSTACK_BASE) {
            limit = PS_CSTACK_BASE;             /* the cells above hold plain numbers (cell_tok_index): the destination cells are many */
        }
        for (size_t i = 0; i < limit; ++i) {
            uint32_t index = cell_tok_index(CELL(r, i), region->data[i]);
            if (index >= t->count) { fprintf(stderr, "NuTeX: cell %d/%zu holds token-list index %u past the table\n", r, i, index); abort(); }
            ++seen[index];
        }
    }
    for (size_t i = 0; i < s->save_length; ++i) {
        const SaveEntry *e = &s->save[i];
        if (e->kind == SAVE_RESTORE && s->regions[CELL_REGION(e->cell)].holds_toks) ++seen[cell_tok_index(e->cell, e->value)];
    }
    rec_count_holders(s, seen_rec);
    size_t tokens = 0, rec_only = 0;
    for (size_t i = 1; i < t->count; ++i) {
        if (!entry_live(t, i)) {
            if (seen[i] || seen_rec[i]) { fprintf(stderr, "NuTeX: released holder-table entry %zu still has %u+%u holders\n", i, seen[i], seen_rec[i]); abort(); }
            continue;
        }
        tokens += entry_tokens(t, i);
        if (seen[i] != t->refs[i] || seen_rec[i] != t->rrefs[i] || (!seen[i] && !seen_rec[i])) {
            fprintf(stderr, "NuTeX: %s %zu has counts %u+%u but %u+%u holders (state+records)\n", t->lists[i] ? "token list" : "box", i, t->refs[i], t->rrefs[i], seen[i], seen_rec[i]);
            abort();
        }
        if (!seen[i]) rec_only += entry_tokens(t, i);
    }
    if (tokens != t->tokens) { fprintf(stderr, "NuTeX: token total %zu, counted %zu\n", t->tokens, tokens); abort(); }
    if (rec_only != t->rec_only) { fprintf(stderr, "NuTeX: record-only tokens %zu, counted %zu\n", t->rec_only, rec_only); abort(); }
    free(seen);
    free(seen_rec);
}

static uint32_t glue_hash(GlueSpec g) {
    uint32_t h = 2166136261u;
    h = (h ^ (uint32_t)g.width) * 16777619u;
    h = (h ^ (uint32_t)g.stretch) * 16777619u;
    h = (h ^ (uint32_t)g.shrink) * 16777619u;
    h = (h ^ g.stretch_order) * 16777619u;
    h = (h ^ g.shrink_order) * 16777619u;
    h = (h ^ g.fresh) * 16777619u;
    return h;
}

static bool glue_equal(GlueSpec a, GlueSpec b) {
    return a.width == b.width && a.stretch == b.stretch && a.shrink == b.shrink &&
           a.stretch_order == b.stretch_order && a.shrink_order == b.shrink_order && a.fresh == b.fresh;
}

static void gluetab_rehash(GlueTable *t, size_t slot_capacity);

/* After the format snapshot filled the tables (fmt.c): rebuild the lookup slots. */
void tables_rehash_after_load(TexState *s) {
    size_t cap = 64;
    while (cap < s->toktab.count * 2 + 2) cap *= 2;
    toktab_rehash(&s->toktab, cap);
    cap = 64;
    while (cap < s->gluetab.count * 2 + 2) cap *= 2;
    gluetab_rehash(&s->gluetab, cap);
}

static void gluetab_rehash(GlueTable *t, size_t slot_capacity) {
    free(t->slots);
    t->slot_capacity = slot_capacity;
    t->slots = xcalloc(slot_capacity, sizeof *t->slots);
    for (size_t i = 1; i < t->count; ++i) {
        size_t slot = glue_hash(t->specs[i]) & (slot_capacity - 1);
        while (t->slots[slot]) slot = (slot + 1) & (slot_capacity - 1);
        t->slots[slot] = (uint32_t)i;
    }
}

uint32_t gluetab_intern(TexState *s, GlueSpec g) {
    GlueTable *t = &s->gluetab;
    if (g.width == 0 && g.stretch == 0 && g.shrink == 0 && !g.fresh) return 0;      /* TeX's trap_zero_glue */
    if (g.stretch == 0) g.stretch_order = 0;
    if (g.shrink == 0) g.shrink_order = 0;
    size_t mask = t->slot_capacity - 1, slot = glue_hash(g) & mask;
    while (t->slots[slot]) {
        if (glue_equal(g, t->specs[t->slots[slot]])) return t->slots[slot];
        slot = (slot + 1) & mask;
    }
    if (t->count == t->capacity) {
        t->capacity *= 2;
        t->specs = xrealloc(t->specs, t->capacity * sizeof *t->specs);
    }
    uint32_t index = (uint32_t)t->count++;
    t->specs[index] = g;
    t->slots[slot] = index;
    if (t->count * 2 > t->slot_capacity) gluetab_rehash(t, t->slot_capacity * 2);
    return index;
}

GlueSpec gluetab_get(TexState *s, uint32_t index) { return s->gluetab.specs[index]; }

/* ---- date and time (roadmap 4.6: fixed at process start, SOURCE_DATE_EPOCH honoured) ---- */

void init_date_and_time(TexState *s) {
    time_t now = time(NULL);
    struct tm tmv;
    const char *epoch = getenv("SOURCE_DATE_EPOCH");
    if (epoch && *epoch) {
        char *end;
        long long v = strtoll(epoch, &end, 10);
        if (!*end) { now = (time_t)v; gmtime_r(&now, &tmv); }
        else localtime_r(&now, &tmv);
    } else localtime_r(&now, &tmv);
    s->start_time = (long)now;
    s->start_utc = epoch && *epoch;
    cell_set(s, CELL(REGION_INT, INT_TIME), tmv.tm_hour * 60 + tmv.tm_min, true);
    cell_set(s, CELL(REGION_INT, INT_DAY), tmv.tm_mday, true);
    cell_set(s, CELL(REGION_INT, INT_MONTH), tmv.tm_mon + 1, true);
    cell_set(s, CELL(REGION_INT, INT_YEAR), tmv.tm_year + 1900, true);
}

/* INITEX's starting values. */
TexState *state_new(bool etex_mode, bool unicode) {
    TexState *s = xcalloc(1, sizeof *s);
    s->etex_mode = etex_mode;
    s->unicode = unicode;
    /* the input stack, whole (state.h); the level below the first stays cleared */
    InputLevel *levels = xcalloc(INPUT_STACK_MAX + 1, sizeof *levels);
    s->input = levels + 1;
    s->input_top = levels;
    s->unit_files = 1;              /* without a recorder only the root file's lines are old (expand.c, current_line_is_old) */
    s->rec_serial = 1;
    names_init(&s->names);
    s->names.utf8 = unicode;
    s->max_print_line = 79;
    s->error_line = 79;
    s->half_error_line = 50;
    s->cur_cs = NAME_NONE;
    s->warning_index = NAME_NONE;
    s->mode = VMODE_ID;
    s->align_state = 1000000;
    s->deletions_allowed = true;
    s->if_limit = 0;

    s->toktab.capacity = 64;
    s->toktab.lists = xcalloc(s->toktab.capacity, sizeof *s->toktab.lists);
    s->toktab.boxes = xcalloc(s->toktab.capacity, sizeof *s->toktab.boxes);
    s->toktab.refs = xcalloc(s->toktab.capacity, sizeof *s->toktab.refs);
    s->toktab.rrefs = xcalloc(s->toktab.capacity, sizeof *s->toktab.rrefs);
    s->regions[REGION_MEANING].holds_toks = s->regions[REGION_TOKS].holds_toks = true;
    s->regions[REGION_TOKSREG].holds_toks = s->regions[REGION_PSEUDO].holds_toks = true;
    s->regions[REGION_BOX].holds_toks = true;           /* box registers hold entries of the same table */
    s->regions[REGION_INTERCHAR].holds_toks = true;
    s->toktab.lists[0] = toklist_new(NULL, 0);
    s->toktab.count = 1;
    toktab_rehash(&s->toktab, 64);
    s->gluetab.capacity = 64;
    s->gluetab.specs = xcalloc(s->gluetab.capacity, sizeof *s->gluetab.specs);
    s->gluetab.count = 1;
    gluetab_rehash(&s->gluetab, 64);

    Region *catcode = &s->regions[REGION_CATCODE];
    catcode->deflt = CAT_OTHER;
    region_grow(catcode, 256);
    for (int c = 'a'; c <= 'z'; ++c) { catcode->data[c] = CAT_LETTER; catcode->data[c - 32] = CAT_LETTER; }
    catcode->data[0] = CAT_IGNORE;
    catcode->data['\r'] = CAT_CAR_RET;
    catcode->data[' '] = CAT_SPACER;
    catcode->data['\\'] = 0;            /* escape */
    catcode->data['%'] = CAT_COMMENT;
    catcode->data[127] = CAT_INVALID;

    Region *lc = &s->regions[REGION_LCCODE], *uc = &s->regions[REGION_UCCODE], *sf = &s->regions[REGION_SFCODE];
    Region *mc = &s->regions[REGION_MATHCODE], *dc = &s->regions[REGION_DELCODE];
    sf->deflt = 1000; dc->deflt = -1;
    region_grow(lc, 256); region_grow(uc, 256); region_grow(sf, 256); region_grow(mc, 256); region_grow(dc, 256);
    for (int c = 0; c < 256; ++c) mc->data[c] = c;
    for (int c = '0'; c <= '9'; ++c) mc->data[c] = 0x7000 + c;
    for (int c = 'a'; c <= 'z'; ++c) {
        lc->data[c] = c; lc->data[c - 32] = c;
        uc->data[c] = c - 32; uc->data[c - 32] = c - 32;
        sf->data[c - 32] = 999;
        mc->data[c] = 0x7100 + c; mc->data[c - 32] = 0x7100 + c - 32;
    }
    if (unicode) {
        /* a Unicode document keeps math codes in XeTeX's form, each one exclusive-or its character (math_code_get), so that every
         * character's default (class 0, family 0, itself) is 0 and the region needs no cell for a character never assigned */
        for (int c = 0; c < 256; ++c) {
            mc->data[c] = math_code_store(c, math_code_from_tex(mc->data[c]));
        }
    }
    dc->data['.'] = 0;

    Region *ints = &s->regions[REGION_INT];
    region_grow(ints, INT_PAR_COUNT);
#define INIT_INT(id, name, def, set) ints->data[INT_##id] = (def);
    INT_PARAMS(INIT_INT)
    Region *dimens = &s->regions[REGION_DIMEN];
    region_grow(dimens, DIMEN_PAR_COUNT);
#define INIT_DIMEN(id, name, def, set) dimens->data[DIMEN_##id] = (def);
    DIMEN_PARAMS(INIT_DIMEN)
    region_grow(&s->regions[REGION_GLUE], GLUE_PAR_COUNT);
    region_grow(&s->regions[REGION_MUGLUE], MUGLUE_PAR_COUNT);
    region_grow(&s->regions[REGION_TOKS], TOKS_PAR_COUNT);
    region_grow(&s->regions[REGION_FONTSEL], 64);
    s->regions[REGION_FONTEF].deflt = 1000;           /* \\efcode: every character expands fully unless told otherwise */
    Region *fp = &s->regions[REGION_FONTPAR];
    region_grow(fp, FP_STRIDE);
    fp->data[FP_COUNT] = 7;             /* \nullfont has seven \fontdimen parameters, all zero */
    fp->data[FP_HYPHEN] = '-';
    fp->data[FP_SKEW] = -1;
    region_grow(&s->regions[REGION_FONTCODE], 2048);          /* \\nullfont's tables (font_register does the rest) */
    region_grow(&s->regions[REGION_FONTEF], 256);
    region_grow(&s->regions[REGION_FONTEXP], 16);
    fonts_init(s);
    nest_init(s);
    s->set_box_allowed = true;
    Region *ps = &s->regions[REGION_PSEUDO];
    region_grow(ps, PS_PSEUDO_TOTAL);
    ps->data[PS_PREVDEPTH] = -65536000;     /* ignore_depth */
    ps->data[PS_LAST_NODE_TYPE] = -1;

    region_grow(&s->regions[REGION_MEANING], NAME_FIRST_MULTI);
    primitives_init(s);
    s->par_id = name_lookup(&s->names, (const uint8_t *)"par", 3);
    s->write_loc = name_lookup(&s->names, (const uint8_t *)"write", 5);

#define HIDDEN(field, text, cmd, op) \
    s->field = name_add_hidden(&s->names, (const uint8_t *)(text), strlen(text)); \
    cell_set(s, CELL(REGION_MEANING, s->field), MEANING_MAKE(cmd, op), true);
    s->frozen_protection = name_add_hidden(&s->names, (const uint8_t *)"inaccessible", 12);
    HIDDEN(frozen_relax, "relax", CMD_RELAX, 256)
    HIDDEN(frozen_endgroup, "endgroup", CMD_END_GROUP, 0)
    HIDDEN(frozen_fi, "fi", CMD_FI_OR_ELSE, FI_CODE)
    HIDDEN(frozen_cr, "cr", CAT_CAR_RET, CR_CODE)
    HIDDEN(frozen_endcsname, "endcsname", CMD_END_CS_NAME, 0)
    HIDDEN(frozen_nullfont, "nullfont", CMD_SET_FONT, 0)
    font_cs_register(s, s->frozen_nullfont, 0);
    HIDDEN(frozen_right, "right", CMD_LEFT_RIGHT, N_RIGHT)
    {
        Token end_match = TOK_SPECIAL(SPEC_END_MATCH, 0);
        uint32_t empty_macro = toktab_intern(s, toklist_new(&end_match, 1));
        HIDDEN(frozen_end_write, "endwrite", CMD_OUTER_CALL, empty_macro)
    }
    HIDDEN(frozen_primitive, "pdfprimitive", CMD_RELAX, 256)
    /* alignments (M7): both are called \endtemplate; one is the command read out of a template, one the command inside it */
    HIDDEN(frozen_endv, "endtemplate", CMD_ENDV, 0)
    HIDDEN(frozen_end_template, "endtemplate", CMD_END_TEMPLATE, 0)
    s->frozen_last = s->frozen_end_template;
    init_date_and_time(s);
    return s;
}

void state_free(TexState *s) {
    if (!s) return;
    for (int i = 0; i < REGION_COUNT_; ++i) {
        free(s->regions[i].data); free(s->regions[i].level); free(s->regions[i].rstamp); free(s->regions[i].wstamp);
        free(s->regions[i].kstamp); free(s->regions[i].sstamp);
    }
    for (size_t i = 0; i < s->input_length; ++i) {
        if (s->input[i].kind == LV_FILE) {      /* the file fields of a token level are not its own (state.h) */
            free(s->input[i].line); free(s->input[i].name); free(s->input[i].file_storage);
            free(s->input[i].line_lens);
            continue;
        }
        toklist_release(s->input[i].list);
    }
    free(s->input - 1);         /* (allocated with one level below the first) */
    free(s->param_stack);
    free(s->proj.log);
    free(s->terminal_line);
    free(s->pack_merges);
    free(s->cond);
    free(s->save);
    for (size_t i = 0; i < s->toktab.count; ++i) { toklist_release(s->toktab.lists[i]); node_release(s->toktab.boxes[i]); }
    nest_free(s);
    hyph_free(s);
    fonts_free(s);
    for (size_t i = 0; i < s->leaves_cap; ++i) {
        node_release(s->leaves[i].node);
    }
    free(s->leaves);
    free(s->toktab.lists); free(s->toktab.boxes); free(s->toktab.slots); free(s->toktab.refs); free(s->toktab.rrefs); free(s->toktab.free_list);
    free(s->gluetab.specs); free(s->gluetab.slots);
    for (size_t i = 0; i < s->pool_tok_len; ++i) { tokbuf_free(s->pool_tok[i]); free(s->pool_tok[i]); }
    free(s->pool_tok);
    free(s->free_tok);
    for (size_t i = 0; i < s->pool_str_len; ++i) { strbuf_free(s->pool_str[i]); free(s->pool_str[i]); }
    free(s->pool_str);
    free(s->free_str);
    tokbuf_free(&s->message_tokens);
    strbuf_free(&s->message_text);
    strbuf_free(&s->logbuf);
    files_free(s);
    shell_memo_free(s);
    pdf_free(s);
    free(s->ship_saved);
    free(s->ship_matrix);
    ident_free(s);
    names_free(&s->names);
    bool check = s->check_refs;
    /* every node must be gone once the state and its records are (NUTEX_CHECK_REFS), unless a fatal error
     * unwound the stack, which may have dropped the references held in the locals of the running command */
    bool clean = !node_unwound(&s->nodes);
    long left = node_sweep(&s->nodes);
    free(s);
    if (check && clean && left != 0) {
        fprintf(stderr, "NuTeX: %ld nodes still allocated after the state was freed\n", left);
        abort();
    }
}
