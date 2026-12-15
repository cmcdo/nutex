/* Hyphenation data: \patterns, \hyphenation and the lookup that hyphenate (linebreak.c) uses.
 *
 * What a timeline can observe is TeX's trie and exception table. Neither is an eqtb entry, so \patterns and
 * \hyphenation are global; they are state all the same: a unit that adds patterns changes what every later
 * paragraph does. They are therefore cells (roadmap rule 7, region HYPH):
 *
 *   HYPH cell 2*lang      the pattern set of language lang
 *   HYPH cell 2*lang + 1  the exception set of language lang
 *   HYPH cell 512 + lang  the lower-case codes saved with the patterns of language lang (\savinghyphcodes > 0 when
 *                         \patterns ended): the id of a node holding the codes of characters 0..255, or 0 when none were saved
 *
 * A letter of a pattern or an exception, and a saved code, is one byte, or three (the code, big-endian) in a Unicode document, whose
 * characters go up to U+10FFFF (letter_width; the mode is fixed for a run and its format).
 *   PSEUDO PS_TRIE_READY  TeX's "not trie_not_ready": 1 once a paragraph has needed the trie (INITEX packs it then
 *                         and refuses further \patterns: "Too late for \patterns")
 *
 * A cell holds the id of a node of an append-only identity table (HyphTable): a node is (parent node, one pattern
 * or one exception). A set is the chain of nodes up to the root, so adding a pattern makes a new node and
 * writes the cell; equal additions to equal sets are equal ids (the table is interned), so a re-executed unit
 * that adds the same patterns is not a difference. The lookup structures (a trie of patterns, a hash table of
 * exceptions) are derived data: one cache per language, valid for the node id it was built for, moved forward
 * along the chain when the id is a descendant of the cached one and rebuilt otherwise. */
#include "tex.h"

#include <string.h>

enum { HK_PATTERN = 1, HK_EXCEPTION, HK_CODES, HK_CSTACK, HK_LINK, HK_MATCH };
#define HYPH_CODES_CELL(lang) (512 + (lang))

/* ---- the identity table ---- */

/* Node `id` of table t. A node a format snapshot brought is decoded from it the first time (fmt_node_decode): most of the
 * 441,000 nodes of the format of a full TeX tree are patterns of languages a document does not use. */
const HyphNode *hyph_node(TexState *s, HyphTable *t, uint32_t id) {
    static const HyphNode empty_set;            /* node 0, also of a table that has no nodes yet */
    if (id == 0) {
        return &empty_set;
    }
    if (id >= t->count) {
        tex_fatal(s, "an identity node out of range (internal error)");
    }
    HyphNode *n = &t->items[id];
    if (id >= t->borrowed) {
        return n;
    }
    uint8_t bit = (uint8_t)(1u << (id & 7));
    if (t->decoded[id >> 3] & bit) {
        return n;
    }
    if (!fmt_node_decode(t, id, n)) {
        tex_fatal(s, "the format file is damaged (a hyphenation or identity node)");
    }
    t->decoded[id >> 3] |= bit;
    return n;
}

/* The hash slots over the nodes of a table, made on the first lookup by content: a document that adds no pattern and no
 * exception follows the chains by index and never looks, and the nodes of a format snapshot (441,000 for a full TeX tree) are
 * then never decoded all. */
static void table_slots_build(TexState *s, HyphTable *t, size_t cap) {
    free(t->slots);
    t->slot_cap = cap;
    t->slots = xcalloc(cap, sizeof *t->slots);
    for (uint32_t k = 1; k < t->count; ++k) {
        const HyphNode *n = hyph_node(s, t, k);
        size_t i = (size_t)n->hash & (cap - 1);
        while (t->slots[i] != 0) {
            i = (i + 1) & (cap - 1);
        }
        t->slots[i] = k;
    }
}

uint64_t hyph_node_hash(uint32_t parent, int kind, int lang, const uint8_t *data, size_t length) {
    uint64_t hash = 14695981039346656037ull;
    hash = fnv1a64(hash, (const uint8_t *)&parent, sizeof parent);
    uint8_t head[2] = {(uint8_t)kind, (uint8_t)lang};
    hash = fnv1a64(hash, head, 2);
    hash = fnv1a64(hash, data, length);
    return hash;
}

/* The id of the node (parent, kind, lang, data) of table t, made if there is none. */
static uint32_t table_intern(TexState *s, HyphTable *t, uint32_t parent, int kind, int lang, const uint8_t *data, size_t length) {
    uint64_t hash = hyph_node_hash(parent, kind, lang, data, length);
    if (t->count == 0) {
        t->cap = 256;
        t->items = xcalloc(t->cap, sizeof *t->items);
        t->count = 1;                                   /* node 0 is the empty set */
    }
    if (t->slot_cap == 0) {
        size_t cap = 1024;
        while (cap < (t->count + 1) * 2) {
            cap *= 2;
        }
        table_slots_build(s, t, cap);
    }
    for (size_t i = (size_t)hash & (t->slot_cap - 1);; i = (i + 1) & (t->slot_cap - 1)) {
        uint32_t id = t->slots[i];
        if (id == 0) {
            break;
        }
        const HyphNode *n = hyph_node(s, t, id);
        if (n->hash == hash && n->parent == parent && n->kind == kind && n->lang == lang && n->length == length &&
            (length == 0 || memcmp(n->data, data, length) == 0)) {
            return id;
        }
    }
    if (t->count == t->cap) {
        size_t old_cap = t->cap;
        t->cap *= 2;
        t->items = xrealloc(t->items, t->cap * sizeof *t->items);
        memset(t->items + old_cap, 0, (t->cap - old_cap) * sizeof *t->items);
    }
    uint32_t id = (uint32_t)t->count;
    t->count += 1;
    HyphNode *n = &t->items[id];
    n->parent = parent;
    n->kind = (uint8_t)kind;
    n->lang = (uint8_t)lang;
    n->length = (uint32_t)length;
    n->hash = hash;
    n->data = xmalloc(length ? length : 1);
    memcpy(n->data, data, length);
    if ((t->count + 1) * 2 > t->slot_cap) {
        table_slots_build(s, t, t->slot_cap * 2);
    } else {
        for (size_t i = (size_t)hash & (t->slot_cap - 1);; i = (i + 1) & (t->slot_cap - 1)) {
            if (t->slots[i] == 0) {
                t->slots[i] = id;
                break;
            }
        }
    }
    return id;
}

/* Appends node (parent, kind, lang, data) to table t as the next id, without looking for an equal one: a saved session gives back
 * the nodes its tables had, in order (session.c, roadmap 5.44). The hash slots are made again on the next lookup by content. The
 * parent must be an earlier node. */
uint32_t hyph_table_append(HyphTable *t, uint32_t parent, int kind, int lang, const uint8_t *data, size_t length) {
    if (t->count == 0) {
        t->cap = 256;
        t->items = xcalloc(t->cap, sizeof *t->items);
        t->count = 1;                                   /* node 0 is the empty set */
    }
    if (t->count == t->cap) {
        size_t old_cap = t->cap;
        t->cap *= 2;
        t->items = xrealloc(t->items, t->cap * sizeof *t->items);
        memset(t->items + old_cap, 0, (t->cap - old_cap) * sizeof *t->items);
    }
    free(t->slots);
    t->slots = NULL;
    t->slot_cap = 0;
    uint32_t id = (uint32_t)t->count;
    t->count += 1;
    HyphNode *n = &t->items[id];
    n->parent = parent;
    n->kind = (uint8_t)kind;
    n->lang = (uint8_t)lang;
    n->length = (uint32_t)length;
    n->hash = hyph_node_hash(parent, kind, lang, data, length);
    n->data = xmalloc(length + 1);                   /* (never empty: an empty node still has its allocation) */
    if (length > 0) {
        memcpy(n->data, data, length);
    }
    return id;
}

static uint32_t hyph_intern(TexState *s, uint32_t parent, int kind, int lang, const uint8_t *data, size_t length) {
    return table_intern(s, &s->hyph, parent, kind, lang, data, length);
}

/* A table of the same kind serves the other append-only identity data of the core (colour stacks: pdfext.c; links: page.c). */
uint32_t ident_intern(TexState *s, uint32_t parent, int kind, int flags, const uint8_t *data, size_t length) {
    return table_intern(s, &s->ident, parent, kind, flags, data, length);
}
const HyphNode *ident_node(TexState *s, uint32_t id) { return hyph_node(s, &s->ident, id); }

/* ---- derived lookup structures ---- */

typedef struct { uint32_t child, sibling; uint32_t digits; uint32_t ch; } TrieNode;

/* The bytes of one letter in the data of a pattern or an exception. */
static size_t letter_width(const TexState *s) {
    if (s->unicode) {
        return 3;
    }
    return 1;
}

static void letter_put(uint8_t *at, size_t width, int c) {
    if (width == 1) {
        at[0] = (uint8_t)c;
        return;
    }
    at[0] = (uint8_t)((c >> 16) & 0xFF);
    at[1] = (uint8_t)((c >> 8) & 0xFF);
    at[2] = (uint8_t)(c & 0xFF);
}

static uint32_t letter_get(const uint8_t *at, size_t width) {
    if (width == 1) {
        return at[0];
    }
    return ((uint32_t)at[0] << 16) | ((uint32_t)at[1] << 8) | (uint32_t)at[2];
}
typedef struct { uint32_t hash; uint32_t key, key_len, pos, pos_len; bool live; } ExcEnt;

typedef struct HyphLang {
    uint32_t pat_id, exc_id;
    TrieNode *trie; size_t ntrie, trie_cap;       /* node 0 is the root */
    uint8_t *digits; size_t ndigits, digits_cap;  /* [k+1 digits] per pattern, at offsets >= 1 */
    ExcEnt *exc; size_t exc_cap, exc_count;       /* open addressing */
    uint8_t *pool; size_t npool, pool_cap;        /* exception keys and positions */
} HyphLang;

static void lang_reset(HyphLang *L, bool patterns, bool exceptions) {
    if (patterns) {
        L->ntrie = 1;
        if (!L->trie) { L->trie_cap = 64; L->trie = xmalloc(L->trie_cap * sizeof *L->trie); }
        memset(&L->trie[0], 0, sizeof L->trie[0]);
        L->ndigits = 1;
        L->pat_id = 0;
    }
    if (exceptions) {
        free(L->exc); L->exc = NULL; L->exc_cap = L->exc_count = 0;
        L->npool = 0;
        L->exc_id = 0;
    }
}

static void pool_put(HyphLang *L, const uint8_t *p, size_t n, uint32_t *off) {
    if (L->npool + n > L->pool_cap) {
        L->pool_cap = (L->npool + n) * 2 + 64;
        L->pool = xrealloc(L->pool, L->pool_cap);
    }
    *off = (uint32_t)L->npool;
    memcpy(L->pool + L->npool, p, n);
    L->npool += n;
}

static ExcEnt *exc_find(HyphLang *L, const uint8_t *key, size_t n, uint32_t hash, bool create) {
    if (!L->exc_cap) {
        if (!create) return NULL;
        L->exc_cap = 64;
        L->exc = xcalloc(L->exc_cap, sizeof *L->exc);
    }
    if (create && (L->exc_count + 1) * 2 > L->exc_cap) {
        ExcEnt *old = L->exc;
        size_t ocap = L->exc_cap;
        L->exc_cap *= 2;
        L->exc = xcalloc(L->exc_cap, sizeof *L->exc);
        for (size_t k = 0; k < ocap; ++k)
            if (old[k].live)
                for (size_t i = old[k].hash & (L->exc_cap - 1);; i = (i + 1) & (L->exc_cap - 1))
                    if (!L->exc[i].live) { L->exc[i] = old[k]; break; }
        free(old);
    }
    for (size_t i = hash & (L->exc_cap - 1);; i = (i + 1) & (L->exc_cap - 1)) {
        ExcEnt *e = &L->exc[i];
        if (!e->live) {
            if (!create) return NULL;
            e->live = true; e->hash = hash;
            ++L->exc_count;
            return e;
        }
        if (e->hash == hash && e->key_len == n && memcmp(L->pool + e->key, key, n) == 0) return e;
    }
}

static void apply_pattern(HyphLang *L, const uint8_t *data, size_t length, size_t width) {
    size_t k = data[0];
    if (length != 1 + width * k + k + 1) return;
    const uint8_t *letters = data + 1, *hyf = data + 1 + width * k;
    uint32_t q = 0;
    for (size_t i = 0; i < k; ++i) {
        uint32_t c = letter_get(letters + width * i, width);
        uint32_t p = L->trie[q].child;
        while (p && L->trie[p].ch != c) p = L->trie[p].sibling;
        if (!p) {
            if (L->ntrie == L->trie_cap) { L->trie_cap *= 2; L->trie = xrealloc(L->trie, L->trie_cap * sizeof *L->trie); }
            p = (uint32_t)L->ntrie++;
            L->trie[p].ch = c; L->trie[p].child = 0; L->trie[p].digits = 0;
            L->trie[p].sibling = L->trie[q].child;
            L->trie[q].child = p;
        }
        q = p;
    }
    bool any = false;
    for (size_t i = 0; i <= k; ++i) if (hyf[i]) any = true;
    if (!any) { L->trie[q].digits = 0; return; }
    if (L->ndigits + k + 1 > L->digits_cap) {
        L->digits_cap = (L->ndigits + k + 1) * 2 + 64;
        L->digits = xrealloc(L->digits, L->digits_cap);
    }
    L->trie[q].digits = (uint32_t)L->ndigits;
    memcpy(L->digits + L->ndigits, hyf, k + 1);
    L->ndigits += k + 1;
}

static void apply_exception(HyphLang *L, const uint8_t *data, size_t length, size_t width) {
    size_t m = width * data[0];             /* (the bytes of the key) */
    if (length < 2 + m) return;
    size_t np = data[1 + m];
    if (length != 2 + m + np) return;
    uint32_t hash = fnv1a32(FNV1A32_START, data + 1, m);
    ExcEnt *e = exc_find(L, data + 1, m, hash, true);
    pool_put(L, data + 1, m, &e->key);
    e->key_len = (uint32_t)m;
    pool_put(L, data + 2 + m, np, &e->pos);
    e->pos_len = (uint32_t)np;
}

static HyphLang *lang_get(TexState *s, int lang) {
    if (!s->hyph_lang[lang]) {
        s->hyph_lang[lang] = xcalloc(1, sizeof(HyphLang));
        lang_reset(s->hyph_lang[lang], true, true);
    }
    return s->hyph_lang[lang];
}

/* Brings the cache of one kind up to node `id`. */
static HyphLang *lang_sync(TexState *s, int lang, uint32_t pat_id, uint32_t exc_id) {
    HyphLang *L = lang_get(s, lang);
    for (int kind = HK_PATTERN; kind <= HK_EXCEPTION; ++kind) {
        uint32_t want = kind == HK_PATTERN ? pat_id : exc_id;
        uint32_t *have = kind == HK_PATTERN ? &L->pat_id : &L->exc_id;
        if (*have == want) continue;
        /* is `want` a descendant of `have`? collect the nodes above `have` */
        size_t n = 0, cap = 64;
        uint32_t *stack = xmalloc(cap * sizeof *stack);
        uint32_t id = want;
        while (id != *have && id != 0) {
            if (n == cap) { cap *= 2; stack = xrealloc(stack, cap * sizeof *stack); }
            stack[n++] = id;
            id = hyph_node(s, &s->hyph, id)->parent;
        }
        if (id != *have) {                               /* not a descendant: start again from the empty set */
            lang_reset(L, kind == HK_PATTERN, kind == HK_EXCEPTION);
        }
        while (n > 0) {
            const HyphNode *node = hyph_node(s, &s->hyph, stack[--n]);
            if (kind == HK_PATTERN) apply_pattern(L, node->data, node->length, letter_width(s));
            else apply_exception(L, node->data, node->length, letter_width(s));
        }
        *have = want;
        free(stack);
    }
    return L;
}

static void table_free(HyphTable *t) {
    size_t first_owned = 1;
    if (t->borrowed > first_owned) {
        first_owned = t->borrowed;              /* the nodes of a format snapshot point into its bytes */
    }
    for (size_t i = first_owned; i < t->count; ++i) {
        free(t->items[i].data);
    }
    free(t->items);
    free(t->slots);
    free(t->decoded);
    for (size_t i = 0; i < t->fmt_nchunks; ++i) {
        free(t->fmt_chunks[i]);
    }
    free(t->fmt_chunks);
    memset(t, 0, sizeof *t);
}

void hyph_free(TexState *s) {
    for (int i = 0; i < 256; ++i) {
        HyphLang *L = s->hyph_lang[i];
        if (!L) continue;
        free(L->trie); free(L->digits); free(L->exc); free(L->pool); free(L);
        s->hyph_lang[i] = NULL;
    }
    table_free(&s->hyph);
    table_free(&s->ident);
}

/* pdfTeX's set_hyph_index/set_lc_code: the code of c for hyphenation in language lang */
int hyph_lc_code(TexState *s, int lang, int c) {
    uint32_t id = (uint32_t)cell_get(s, CELL(REGION_HYPH, HYPH_CODES_CELL(lang)));
    if (id == 0) return (int)cell_get(s, CELL(REGION_LCCODE, c));
    if (c < 0) {
        return 0;
    }
    if (c >= 256) {
        if (s->unicode) {
            return (int)cell_get(s, CELL(REGION_LCCODE, c));     /* (XeTeX saves the codes of 0..255 only) */
        }
        return 0;
    }
    size_t width = letter_width(s);
    const HyphNode *codes = hyph_node(s, &s->hyph, id);
    if (codes->length != 256 * width) {
        return 0;                               /* (a node of the codes always has 256: hyph_intern of HK_CODES) */
    }
    return (int)letter_get(codes->data + width * (size_t)c, width);
}

long cur_lang_value(TexState *s) {
    long l = (long)cell_get(s, CELL(REGION_INT, INT_LANGUAGE));
    return (l <= 0 || l > 255) ? 0 : l;
}

int norm_min(long h) { return h <= 0 ? 1 : h >= 63 ? 63 : (int)h; }

/* ---- lookup for hyphenate ---- */

/* TeX's "Find hyphen locations for the word in hc[1..hn]": fills hyf[0..hn]; false = no patterns apply and nothing
 * was found ("return"). hc[0..hn+2] is scratch. */
bool hyph_find(TexState *s, int lang, const int *hc, int hn, uint8_t *hyf, int l_hyf, int r_hyf) {
    uint32_t pat_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang));
    uint32_t exc_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang + 1));
    for (int j = 0; j <= hn; ++j) hyf[j] = 0;
    if (pat_id == 0 && exc_id == 0) return false;
    HyphLang *L = lang_sync(s, lang, pat_id, exc_id);
    bool found = false;
    if (L->exc_count) {
        size_t width = letter_width(s);
        uint8_t key[3 * 64];
        for (int j = 1; j <= hn; ++j) letter_put(key + width * (size_t)(j - 1), width, hc[j]);
        size_t key_len = width * (size_t)hn;
        ExcEnt *e = exc_find(L, key, key_len, fnv1a32(FNV1A32_START, key, key_len), false);
        if (e) {
            for (uint32_t k = 0; k < e->pos_len; ++k) {
                unsigned pos = L->pool[e->pos + k];
                if ((int)pos <= hn) hyf[pos] = 1;
            }
            found = true;
        }
    }
    if (!found) {
        if (pat_id == 0) return false;                    /* no patterns for cur_lang */
        int word[70];
        word[0] = 0;
        for (int j = 1; j <= hn; ++j) word[j] = hc[j];
        word[hn + 1] = 0;
        word[hn + 2] = -1;                                /* (the end: no letter) */
        for (int j = 0; j <= hn - r_hyf + 1; ++j) {
            uint32_t q = 0;
            for (int l = j; word[l] != -1; ++l) {
                uint32_t p = L->trie[q].child;
                while (p && L->trie[p].ch != (uint32_t)word[l]) p = L->trie[p].sibling;
                if (!p) break;
                q = p;
                if (L->trie[q].digits) {
                    const uint8_t *d = L->digits + L->trie[q].digits;
                    int k = l - j + 1;                    /* the pattern has k letters, k+1 digits */
                    for (int i = 0; i <= k; ++i) {
                        int pos = j + i - 1;
                        if (pos >= 0 && pos <= hn && d[i] > hyf[pos]) hyf[pos] = d[i];
                    }
                }
            }
        }
    }
    for (int j = 0; j < l_hyf; ++j) hyf[j] = 0;
    for (int j = 0; j < r_hyf; ++j) if (hn - j >= 0) hyf[hn - j] = 0;
    return true;
}

/* ---- \patterns ---- */

void new_patterns(TexState *s) {
    if (cell_get(s, CELL(REGION_PSEUDO, PS_TRIE_READY)) != 0) {
        print_err(s, "Too late for ");
        print_esc_lit(s, "patterns");
        error_end(s);
        TokList *l = scan_toks(s, false, false);
        toklist_release(l);
        return;
    }
    int lang = (int)cur_lang_value(s);
    scan_left_brace(s);
    uint32_t pat_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang));
    uint32_t exc_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang + 1));
    HyphLang *L = lang_sync(s, lang, pat_id, exc_id);
    int k = 0;
    int hc[70];
    uint8_t hyf[70];
    hyf[0] = 0;
    bool digit_sensed = false;
    for (;;) {
        get_x_token(s);
        switch (s->cur_cmd) {
        case CAT_LETTER: case CAT_OTHER:
            if (digit_sensed || s->cur_chr < '0' || s->cur_chr > '9') {
                long c = s->cur_chr;
                if (c == '.') c = 0;
                else {
                    c = (long)cell_get(s, CELL(REGION_LCCODE, c));
                    if (c == 0) {
                        print_err(s, "Nonletter");
                        error_end(s);
                    }
                }
                if (k < 63) { ++k; hc[k] = (int)c; hyf[k] = 0; digit_sensed = false; }
            } else if (k < 63) {
                hyf[k] = (uint8_t)(s->cur_chr - '0');
                digit_sensed = true;
            }
            break;
        case CAT_SPACER: case CAT_RIGHT_BRACE:
            if (k > 0) {
                /* Insert a new pattern into the table */
                if (hc[1] == 0) hyf[0] = 0;
                if (hc[k] == 0) hyf[k] = 0;
                size_t width = letter_width(s);
                uint8_t data[1 + 3 * 64 + 64 + 1];
                data[0] = (uint8_t)k;
                for (int i = 1; i <= k; ++i) letter_put(data + 1 + width * (size_t)(i - 1), width, hc[i]);
                for (int i = 0; i <= k; ++i) data[1 + width * (size_t)k + (size_t)i] = hyf[i];
                size_t length = 1 + width * (size_t)k + (size_t)k + 1;
                /* a pattern already there with a nonzero operation is a duplicate; the new one replaces it */
                uint32_t q = 0;
                bool dup = false;
                for (int i = 1; i <= k; ++i) {
                    uint32_t p = L->trie[q].child;
                    while (p && L->trie[p].ch != (uint32_t)hc[i]) p = L->trie[p].sibling;
                    if (!p) { q = 0; goto nodup; }
                    q = p;
                }
                dup = L->trie[q].digits != 0;
            nodup:
                if (dup) {
                    print_err(s, "Duplicate pattern");
                    error_end(s);
                }
                pat_id = hyph_intern(s, pat_id, HK_PATTERN, lang, data, length);
                apply_pattern(L, data, length, width);
                L->pat_id = pat_id;
            }
            if (s->cur_cmd == CAT_RIGHT_BRACE) goto done;
            k = 0; hyf[0] = 0; digit_sensed = false;
            break;
        default:
            print_err(s, "Bad ");
            print_esc_lit(s, "patterns");
            error_end(s);
            break;
        }
    }
done:
    cell_set(s, CELL(REGION_HYPH, 2 * lang), pat_id, true);
    if ((long)cell_get(s, CELL(REGION_INT, INT_SAVINGHYPHCODES)) > 0) {
        size_t width = letter_width(s);
        uint8_t codes[3 * 256];
        for (int c = 0; c < 256; ++c) letter_put(codes + width * (size_t)c, width, (int)cell_get(s, CELL(REGION_LCCODE, c)));
        uint32_t id = hyph_intern(s, 0, HK_CODES, lang, codes, 256 * width);
        cell_set(s, CELL(REGION_HYPH, HYPH_CODES_CELL(lang)), id, true);
    }
}

/* ---- \hyphenation ---- */

void new_hyph_exceptions(TexState *s) {
    scan_left_brace(s);
    int lang = (int)cur_lang_value(s);
    uint32_t pat_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang));
    uint32_t exc_id = (uint32_t)cell_get(s, CELL(REGION_HYPH, 2 * lang + 1));
    HyphLang *L = lang_sync(s, lang, pat_id, exc_id);
    int n = 0;
    int hc[70];
    uint8_t pos[70];
    int np = 0;
    for (;;) {
        get_x_token(s);
    reswitch:
        switch (s->cur_cmd) {
        case CAT_LETTER: case CAT_OTHER: case CMD_CHAR_GIVEN:
            if (s->cur_chr == '-') {
                if (n < 63 && np < 70) pos[np++] = (uint8_t)n;
            } else {
                long c = hyph_lc_code(s, lang, (int)s->cur_chr);
                if (c == 0) {
                    print_err(s, "Not a letter");
                    error_end(s);
                } else if (n < 63) {
                    hc[++n] = (int)c;
                }
            }
            break;
        case CMD_CHAR_NUM:
            scan_char_num(s);
            s->cur_chr = s->cur_val;
            s->cur_cmd = CMD_CHAR_GIVEN;
            goto reswitch;
        case CAT_SPACER: case CAT_RIGHT_BRACE:
            if (n > 1) {
                size_t width = letter_width(s);
                uint8_t data[2 + 3 * 64 + 70];
                data[0] = (uint8_t)n;
                for (int i = 1; i <= n; ++i) letter_put(data + 1 + width * (size_t)(i - 1), width, hc[i]);
                size_t key_len = width * (size_t)n;
                data[1 + key_len] = (uint8_t)np;
                memcpy(data + 2 + key_len, pos, (size_t)np);
                size_t length = 2 + key_len + (size_t)np;
                exc_id = hyph_intern(s, exc_id, HK_EXCEPTION, lang, data, length);
                apply_exception(L, data, length, width);
                L->exc_id = exc_id;
            }
            if (s->cur_cmd == CAT_RIGHT_BRACE) {
                cell_set(s, CELL(REGION_HYPH, 2 * lang + 1), exc_id, true);
                return;
            }
            n = 0; np = 0;
            break;
        default:
            print_err(s, "Improper ");
            print_esc_lit(s, "hyphenation");
            print_str(s, " will be flushed");
            error_end(s);
            break;
        }
    }
}
