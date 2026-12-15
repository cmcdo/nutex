/* TECkit mappings (teckit.h).
 *
 * A compiled mapping (.tec) is an optional zlib wrapper ('zQmp', the uncompressed length, the deflated bytes) around a file that
 * begins 'qMap': a header of seven 32-bit fields (version, header length, the form flags of the two sides, the counts of names, of
 * forward and of reverse passes), the offsets of the names, then the offsets of the passes. Each forward pass is a table:
 *
 *   type ('U->U'), version, length, flags (1: characters beyond the BMP), the offsets (from the table) of the page map, the lookup
 *   entries, the match classes, the replacement classes, the list of string rules and the rules themselves, four maxima, and the
 *   replacement character.
 *
 * A character's lookup entry is found through the page map (BMP: 256 bytes, the high byte to a page of 256 16-bit entry indexes, 0xFF
 * for none; beyond it a plane map of 17 bytes and a count first) and is either a character (the output), 0xFD... (unmapped: the
 * character itself) or 0xFF nn iiii (nn string rules from index iiii of the rule list). A rule is four counts (match, following
 * context, preceding context, replacement) and 32-bit elements: a match element is a repeat byte (minimum << 4 | maximum), a type
 * byte (0x80 negated, 0x40 not a literal, with 1 a class, 2..4 a group, 5 any character, 6 the end of the text) and a character or
 * a class index; a replacement element is 0 and a character, 1 with the index of the match element and of a replacement class, or 7
 * with the index of the match element whose characters it copies. The rules of an entry are tried in order and the first that
 * matches is applied; a character no rule matches is passed through.
 *
 * Groups (alternatives) are not implemented here: a mapping that has them is refused as such, by name. */
#include "tex.h"
#include "teckit.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct {
    const uint8_t *t;           /* the table */
    uint32_t length;
    bool supplementary;
    uint32_t page_base, lookup_base, match_class_base, rep_class_base, string_list_base, string_rule_base;
    uint32_t nlookups;
} Pass;

struct Teckit {
    uint8_t *data;
    size_t length;
    Pass *passes;
    size_t npasses;
};

#define TEC_MAX_ELEMS 64
#define TEC_MAX_REPEAT 15

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static unsigned rd16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | (unsigned)p[1];
}

void teckit_free(Teckit *t) {
    if (t == NULL) {
        return;
    }
    free(t->data);
    free(t->passes);
    free(t);
}

static Teckit *refuse(Teckit *t, char *why, size_t cap, bool unimplemented, bool *flag, const char *text) {
    snprintf(why, cap, "%s", text);
    *flag = unimplemented;
    teckit_free(t);
    return NULL;
}

/* Checks every rule of a pass: its elements lie in the table and use only what is implemented. */
static bool check_rules(const Pass *p, char *why, size_t cap, bool *unimplemented) {
    if (p->string_rule_base < p->string_list_base || p->string_rule_base > p->length) {
        snprintf(why, cap, "a pass's rule list is outside it");
        return false;
    }
    uint32_t nlist = (p->string_rule_base - p->string_list_base) / 4;
    for (uint32_t i = 0; i < nlist; ++i) {
        uint32_t at = p->string_rule_base + rd32(p->t + p->string_list_base + 4 * i);
        if (at + 4 > p->length) {
            snprintf(why, cap, "a rule is outside its pass");
            return false;
        }
        const uint8_t *r = p->t + at;
        unsigned nmatch = r[0];
        unsigned npost = r[1];
        unsigned npre = r[2];
        unsigned nrep = r[3];
        unsigned nelems = nmatch + npost + npre;
        if (nelems > TEC_MAX_ELEMS || at + 4 + 4 * (nelems + nrep) > p->length) {
            snprintf(why, cap, "a rule is outside its pass");
            return false;
        }
        for (unsigned k = 0; k < nelems; ++k) {
            const uint8_t *e = r + 4 + 4 * k;
            if ((e[1] & 0x40) == 0) {
                continue;
            }
            unsigned type = e[1] & 0x3F;
            if (type >= 2 && type <= 4) {
                snprintf(why, cap, "groups of alternatives in a rule");
                *unimplemented = true;
                return false;
            }
            if (type != 1 && type != 5 && type != 6) {
                snprintf(why, cap, "a match element of type %u", type);
                return false;
            }
        }
        for (unsigned k = 0; k < nrep; ++k) {
            const uint8_t *e = r + 4 + 4 * (nelems + k);
            if (e[0] != 0 && e[0] != 1 && e[0] != 7) {
                snprintf(why, cap, "a replacement element of type %u", e[0]);
                return false;
            }
            if ((e[0] == 1 || e[0] == 7) && e[1] >= nmatch) {
                snprintf(why, cap, "a replacement refers to a match element that is not there");
                return false;
            }
        }
    }
    return true;
}

Teckit *teckit_load(const uint8_t *data, size_t length, char *why, size_t why_cap, bool *unimplemented) {
    *unimplemented = false;
    Teckit *t = xcalloc(1, sizeof *t);
    if (length >= 8 && memcmp(data, "zQmp", 4) == 0) {
        uLongf size = rd32(data + 4);
        if (size > 64u * 1024u * 1024u) {
            return refuse(t, why, why_cap, false, unimplemented, "the mapping is too large");
        }
        t->data = xmalloc((size_t)size + 1);
        int z = uncompress(t->data, &size, data + 8, (uLong)(length - 8));
        if (z != Z_OK) {
            return refuse(t, why, why_cap, false, unimplemented, "the compressed mapping cannot be read");
        }
        t->length = size;
    } else {
        t->data = xmalloc(length + 1);
        memcpy(t->data, data, length);
        t->length = length;
    }
    const uint8_t *d = t->data;
    if (t->length < 32 || memcmp(d, "qMap", 4) != 0) {
        return refuse(t, why, why_cap, false, unimplemented, "not a compiled TECkit mapping");
    }
    uint32_t form_lhs = rd32(d + 12);
    uint32_t form_rhs = rd32(d + 16);
    uint32_t nnames = rd32(d + 20);
    uint32_t nfwd = rd32(d + 24);
    if ((form_lhs & 0xFFFFu) != 0 || (form_rhs & 0xFFFFu) != 0) {
        return refuse(t, why, why_cap, true, unimplemented, "Unicode normalization forms in a mapping");
    }
    if ((form_lhs >> 16) != 1 || (form_rhs >> 16) != 1) {
        return refuse(t, why, why_cap, false, unimplemented, "not a Unicode-to-Unicode mapping");
    }
    if (nnames > 1024 || nfwd == 0 || nfwd > 64 || 32 + 4 * ((size_t)nnames + nfwd) > t->length) {
        return refuse(t, why, why_cap, false, unimplemented, "a damaged mapping header");
    }
    t->passes = xcalloc(nfwd, sizeof *t->passes);
    t->npasses = nfwd;
    for (uint32_t i = 0; i < nfwd; ++i) {
        uint32_t offset = rd32(d + 32 + 4 * ((size_t)nnames + i));
        if ((size_t)offset + 0x30 > t->length) {
            return refuse(t, why, why_cap, false, unimplemented, "a pass is outside the mapping");
        }
        Pass *p = &t->passes[i];
        p->t = d + offset;
        if (memcmp(p->t, "U->U", 4) != 0) {
            return refuse(t, why, why_cap, true, unimplemented, "a pass that is not Unicode to Unicode");
        }
        p->length = rd32(p->t + 8);
        if ((size_t)offset + p->length > t->length) {
            return refuse(t, why, why_cap, false, unimplemented, "a pass is outside the mapping");
        }
        p->supplementary = (rd32(p->t + 12) & 1u) != 0;
        p->page_base = rd32(p->t + 16);
        p->lookup_base = rd32(p->t + 20);
        p->match_class_base = rd32(p->t + 24);
        p->rep_class_base = rd32(p->t + 28);
        p->string_list_base = rd32(p->t + 32);
        p->string_rule_base = rd32(p->t + 36);
        if (p->lookup_base > p->length || p->string_list_base < p->lookup_base || p->page_base > p->length) {
            return refuse(t, why, why_cap, false, unimplemented, "a damaged pass");
        }
        p->nlookups = (p->string_list_base - p->lookup_base) / 4;
        if (!check_rules(p, why, why_cap, unimplemented)) {
            teckit_free(t);
            return NULL;
        }
    }
    return t;
}

/* ---- running a pass ---- */

/* The lookup entry of a character; 0xFD000000 (unmapped) when it has none. */
static uint32_t lookup(const Pass *p, uint32_t c) {
    const uint8_t *t = p->t;
    uint32_t page_index = 0;
    uint32_t pages_at = 0;
    if (!p->supplementary) {
        if (c > 0xFFFF) {
            return 0xFD000000u;
        }
        if (p->page_base + 256 > p->length) {
            return 0xFD000000u;
        }
        uint8_t page = t[p->page_base + (c >> 8)];
        if (page == 0xFF) {
            return 0xFD000000u;
        }
        page_index = page;
        pages_at = p->page_base + 256;
    } else {
        uint32_t plane = c >> 16;
        if (plane > 16 || p->page_base + 20 > p->length) {
            return 0xFD000000u;
        }
        uint8_t map = t[p->page_base + plane];
        unsigned nmaps = t[p->page_base + 17];
        if (map == 0xFF || map >= nmaps) {
            return 0xFD000000u;
        }
        uint32_t map_at = p->page_base + 20 + 256 * (uint32_t)map;
        if (map_at + 256 > p->length) {
            return 0xFD000000u;
        }
        uint8_t page = t[map_at + ((c >> 8) & 0xFF)];
        if (page == 0xFF) {
            return 0xFD000000u;
        }
        page_index = page;
        pages_at = p->page_base + 20 + 256 * nmaps;
    }
    uint32_t at = pages_at + 512 * page_index + 2 * (c & 0xFF);
    if (at + 2 > p->length) {
        return 0xFD000000u;
    }
    uint32_t index = rd16(t + at);
    if (index >= p->nlookups) {
        return 0xFD000000u;
    }
    return rd32(t + p->lookup_base + 4 * index);
}

/* Class `index` of the classes at `base`: its members (sorted for a match class) and their count. */
static bool class_members(const Pass *p, uint32_t base, uint32_t index, uint32_t *count, uint32_t *members_at) {
    if (base + 4 * (index + 1) > p->length) {
        return false;
    }
    uint32_t at = base + rd32(p->t + base + 4 * index);
    if (at + 4 > p->length) {
        return false;
    }
    *count = rd32(p->t + at);
    *members_at = at + 4;
    uint32_t size = 2;
    if (p->supplementary) {
        size = 4;
    }
    if (*members_at + size * (uint64_t)*count > p->length) {
        return false;
    }
    return true;
}

static uint32_t class_member(const Pass *p, uint32_t members_at, uint32_t i) {
    if (p->supplementary) {
        return rd32(p->t + members_at + 4 * i);
    }
    return rd16(p->t + members_at + 2 * i);
}

/* The position of c in match class `index`, or -1. */
static long class_find(const Pass *p, uint32_t index, uint32_t c) {
    uint32_t count = 0;
    uint32_t at = 0;
    if (!class_members(p, p->match_class_base, index, &count, &at)) {
        return -1;
    }
    uint32_t lo = 0;
    uint32_t hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t m = class_member(p, at, mid);
        if (m == c) {
            return (long)mid;
        }
        if (m < c) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return -1;
}

/* Whether one character matches an element (not EOS) */
static bool elem_matches_char(const Pass *p, const uint8_t *e, uint32_t c) {
    bool negate = (e[1] & 0x80) != 0;
    bool result = false;
    if ((e[1] & 0x40) == 0) {
        uint32_t literal = rd32(e) & 0x00FFFFFFu;
        result = c == literal;
    } else {
        unsigned type = e[1] & 0x3F;
        if (type == 1) {
            result = class_find(p, rd16(e + 2), c) >= 0;
        } else if (type == 5) {
            result = true;
        } else {
            result = false;
        }
    }
    if (negate) {
        return !result;
    }
    return result;
}

typedef struct {
    const Pass *p;
    const uint8_t *elems;       /* the match then following-context elements */
    unsigned nelems;
    const uint32_t *text;
    size_t n;
    size_t start[TEC_MAX_ELEMS];
    size_t end[TEC_MAX_ELEMS];
} Matcher;

/* Matches elements k.. from position pos, greedily with backtracking. */
static bool match_from(Matcher *m, unsigned k, size_t pos) {
    if (k == m->nelems) {
        return true;
    }
    const uint8_t *e = m->elems + 4 * k;
    unsigned min = e[0] >> 4;
    unsigned max = e[0] & 0x0F;
    if (max == 0x0F) {
        max = 0xFFFF;
    }
    bool eos = (e[1] & 0x40) != 0 && (e[1] & 0x3F) == 6;
    if (eos) {
        bool at_end = pos == m->n;
        if ((e[1] & 0x80) != 0) {
            at_end = !at_end;
        }
        if (!at_end) {
            return false;
        }
        m->start[k] = pos;
        m->end[k] = pos;
        return match_from(m, k + 1, pos);
    }
    size_t count = 0;
    while (count < max && pos + count < m->n && elem_matches_char(m->p, e, m->text[pos + count])) {
        count += 1;
    }
    for (;;) {
        if (count < min) {
            return false;
        }
        m->start[k] = pos;
        m->end[k] = pos + count;
        if (match_from(m, k + 1, pos + count)) {
            return true;
        }
        if (count == 0) {
            return false;
        }
        count -= 1;
    }
}

/* The preceding context, matched backwards from pos (nearest element first), one character per repeat greedily. */
static bool match_before(const Pass *p, const uint8_t *elems, unsigned nelems, const uint32_t *text, size_t pos) {
    for (unsigned k = 0; k < nelems; ++k) {
        const uint8_t *e = elems + 4 * k;
        unsigned min = e[0] >> 4;
        unsigned max = e[0] & 0x0F;
        if (max == 0x0F) {
            max = 0xFFFF;
        }
        bool eos = (e[1] & 0x40) != 0 && (e[1] & 0x3F) == 6;
        if (eos) {
            bool at_start = pos == 0;
            if ((e[1] & 0x80) != 0) {
                at_start = !at_start;
            }
            if (!at_start) {
                return false;
            }
            continue;
        }
        unsigned count = 0;
        while (count < max && pos > 0 && elem_matches_char(p, e, text[pos - 1])) {
            pos -= 1;
            count += 1;
        }
        if (count < min) {
            return false;
        }
    }
    return true;
}

typedef struct {
    uint32_t *data;
    size_t n, cap;
} U32Buf;

static void put(U32Buf *b, uint32_t c) {
    b->data = xgrow(b->data, &b->cap, b->n + 1, sizeof *b->data, 64);
    b->data[b->n] = c;
    b->n += 1;
}

/* Tries a rule at pos: true with what it consumed, its output appended */
static bool apply_rule(const Pass *p, const uint8_t *r, const uint32_t *text, size_t n, size_t pos, U32Buf *out, size_t *consumed) {
    unsigned nmatch = r[0];
    unsigned npost = r[1];
    unsigned npre = r[2];
    unsigned nrep = r[3];
    Matcher m;
    memset(&m, 0, sizeof m);
    m.p = p;
    m.elems = r + 4;
    m.nelems = nmatch + npost;
    m.text = text;
    m.n = n;
    if (!match_from(&m, 0, pos)) {
        return false;
    }
    size_t match_end = pos;
    if (nmatch > 0) {
        match_end = m.end[nmatch - 1];
    }
    if (match_end == pos) {
        return false;
    }
    if (npre > 0 && !match_before(p, r + 4 + 4 * (nmatch + npost), npre, text, pos)) {
        return false;
    }
    const uint8_t *rep = r + 4 + 4 * (nmatch + npost + npre);
    for (unsigned k = 0; k < nrep; ++k) {
        const uint8_t *e = rep + 4 * k;
        if (e[0] == 0) {
            put(out, rd32(e) & 0x00FFFFFFu);
        } else if (e[0] == 7) {
            for (size_t i = m.start[e[1]]; i < m.end[e[1]]; ++i) {
                put(out, text[i]);
            }
        } else {
            const uint8_t *me = r + 4 + 4 * e[1];
            uint32_t rep_class = rd16(e + 2);
            for (size_t i = m.start[e[1]]; i < m.end[e[1]]; ++i) {
                long index = -1;
                if ((me[1] & 0x40) != 0 && (me[1] & 0x3F) == 1) {
                    index = class_find(p, rd16(me + 2), text[i]);
                }
                uint32_t count = 0;
                uint32_t at = 0;
                if (index >= 0 && class_members(p, p->rep_class_base, rep_class, &count, &at) && (uint32_t)index < count) {
                    put(out, class_member(p, at, (uint32_t)index));
                }
            }
        }
    }
    *consumed = match_end - pos;
    return true;
}

static void run_pass(const Pass *p, const uint32_t *text, size_t n, U32Buf *out) {
    size_t pos = 0;
    while (pos < n) {
        uint32_t c = text[pos];
        uint32_t entry = lookup(p, c);
        uint32_t kind = entry >> 24;
        if (kind == 0) {
            put(out, entry);
            pos += 1;
            continue;
        }
        if (kind != 0xFF) {
            /* unmapped (0xFD) and any other kind: the character itself */
            put(out, c);
            pos += 1;
            continue;
        }
        unsigned nrules = (entry >> 16) & 0xFF;
        uint32_t first = entry & 0xFFFF;
        bool done = false;
        for (unsigned i = 0; i < nrules && !done; ++i) {
            uint32_t list_at = p->string_list_base + 4 * (first + i);
            if (list_at + 4 > p->string_rule_base) {
                break;
            }
            const uint8_t *r = p->t + p->string_rule_base + rd32(p->t + list_at);
            size_t consumed = 0;
            if (apply_rule(p, r, text, n, pos, out, &consumed)) {
                pos += consumed;
                done = true;
            }
        }
        if (!done) {
            put(out, c);
            pos += 1;
        }
    }
}

uint16_t *teckit_map(const Teckit *t, const uint16_t *in, size_t n, size_t *out_n) {
    U32Buf cur = {0};
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + ((uint32_t)in[i + 1] - 0xDC00);
            i += 1;
        }
        put(&cur, c);
    }
    for (size_t k = 0; k < t->npasses; ++k) {
        U32Buf next = {0};
        run_pass(&t->passes[k], cur.data, cur.n, &next);
        free(cur.data);
        cur = next;
    }
    uint16_t *out = xmalloc(2 * cur.n + 1);
    size_t m = 0;
    for (size_t i = 0; i < cur.n; ++i) {
        uint32_t c = cur.data[i];
        if (c >= 0x10000 && c <= 0x10FFFF) {
            c -= 0x10000;
            out[m] = (uint16_t)(0xD800 + (c >> 10));
            out[m + 1] = (uint16_t)(0xDC00 + (c & 0x3FF));
            m += 2;
        } else {
            out[m] = (uint16_t)c;
            m += 1;
        }
    }
    free(cur.data);
    *out_n = m;
    return out;
}
