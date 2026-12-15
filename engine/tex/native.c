/* XeTeX's native word and glyph nodes (native.h): the main loop of a native font, the nodes, their measure and their display. */
#include "tex.h"
#include "font.h"
#include "native.h"
#include "teckit.h"

#include <stdlib.h>
#include <string.h>

/* ---- text ---- */

typedef struct {
    uint16_t *data;
    size_t n, cap;
} U16;

static void u16_put(U16 *b, uint16_t c) {
    b->data = xgrow(b->data, &b->cap, b->n + 1, sizeof *b->data, 64);
    b->data[b->n] = c;
    b->n += 1;
}

static void u16_put_usv(U16 *b, uint32_t c) {
    if (c >= 0x10000) {
        u16_put(b, (uint16_t)((c - 0x10000) / 1024 + 0xD800));
        u16_put(b, (uint16_t)((c - 0x10000) % 1024 + 0xDC00));
        return;
    }
    u16_put(b, (uint16_t)c);
}

/* The text of a native word as the node keeps it: UTF-8, but for the code unit 0, written C0 80, and a surrogate that is not half of
 * a pair, written as its three bytes would be (XeTeX's text is UTF-16 code units, any of them; the node's text ends with a zero). */
static char *utf8_of(const uint16_t *text, size_t len) {
    char *out = xmalloc(4 * len + 1);
    size_t m = 0;
    for (size_t i = 0; i < len; ++i) {
        uint32_t c = text[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + ((uint32_t)text[i + 1] - 0xDC00);
            i += 1;
        } else if (c >= 0xD800 && c < 0xE000) {
            out[m] = (char)(0xE0 | (c >> 12));
            out[m + 1] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[m + 2] = (char)(0x80 | (c & 0x3F));
            m += 3;
            continue;
        }
        if (c == 0) {
            out[m] = (char)0xC0;
            out[m + 1] = (char)0x80;
            m += 2;
            continue;
        }
        uint8_t bytes[4];
        int k = utf8_encode(c, bytes);
        memcpy(out + m, bytes, (size_t)k);
        m += (size_t)k;
    }
    out[m] = 0;
    return out;
}

uint16_t *native_text(const Node *p, size_t *len) {
    const uint8_t *t = (const uint8_t *)p->text;
    size_t n = strlen(p->text);
    uint16_t *out = xmalloc(2 * n + 2);
    size_t m = 0;
    size_t i = 0;
    while (i < n) {
        if (t[i] == 0xC0 && i + 1 < n && t[i + 1] == 0x80) {
            out[m] = 0;
            m += 1;
            i += 2;
            continue;
        }
        if (t[i] == 0xED && i + 2 < n && (t[i + 1] & 0xE0) == 0xA0) {
            out[m] = (uint16_t)(0xD000 | ((t[i + 1] & 0x3F) << 6) | (t[i + 2] & 0x3F));
            m += 1;
            i += 3;
            continue;
        }
        int k = 1;
        uint32_t c = utf8_decode(t + i, n - i, &k, NULL);
        if (c >= 0x10000) {
            out[m] = (uint16_t)((c - 0x10000) / 1024 + 0xD800);
            out[m + 1] = (uint16_t)((c - 0x10000) % 1024 + 0xDC00);
            m += 2;
        } else {
            out[m] = (uint16_t)c;
            m += 1;
        }
        i += (size_t)k;
    }
    *len = m;
    return out;
}

/* ---- nodes ---- */

static bool use_glyph_metrics(TexState *s) {
    return cell_get(s, CELL(REGION_INT, INT_XETEXUSEGLYPHMETRICS)) > 0;
}

Node *native_word_new(TexState *s, long f, const uint16_t *text, size_t len) {
    char *utf8 = utf8_of(text, len);
    Node *p = node_new(&s->nodes, N_WHATSIT);
    p->subtype = WS_NATIVE_WORD;
    p->font = (uint16_t)f;
    p->text = utf8;
    OtShaped sh;
    otfont_shape(s, f, text, len, &sh);
    int32_t height = 0;
    int32_t depth = 0;
    otfont_text_height_depth(s, f, &sh, use_glyph_metrics(s), &height, &depth);
    p->width = sh.width;
    p->height = height;
    p->depth = depth;
    ot_shaped_free(&sh);
    return p;
}

Node *native_glyph_new(TexState *s, long f, uint32_t gid) {
    Node *p = node_new(&s->nodes, N_WHATSIT);
    p->subtype = WS_NATIVE_GLYPH;
    p->font = (uint16_t)f;
    p->chr = gid;
    int32_t width = 0;
    int32_t height = 0;
    int32_t depth = 0;
    otfont_glyph_metrics(s, f, gid, use_glyph_metrics(s), &width, &height, &depth);
    p->width = width;
    p->height = height;
    p->depth = depth;
    return p;
}

static void lost_char(TexState *s, long f, uint32_t c) {
    if (otfont_char_glyph(s, f, c) == 0) {
        char_warning(s, f, (int)c);
    }
}

Node *native_character(TexState *s, long f, uint32_t c) {
    U16 text = {0};
    u16_put_usv(&text, c);
    Teckit *mapping = otfont_mapping(s->fonts[f]->ot);
    Node *p = NULL;
    if (mapping != NULL) {
        size_t n = 0;
        uint16_t *mapped = teckit_map(mapping, text.data, text.n, &n);
        p = native_word_new(s, f, mapped, n);
        free(mapped);
    } else {
        if (cell_get(s, CELL(REGION_INT, INT_TRACINGLOSTCHARS)) > 0) {
            lost_char(s, f, c);
        }
        p = native_word_new(s, f, text.data, text.n);
    }
    free(text.data);
    return p;
}

void native_shape(TexState *s, const Node *p, OtShaped *out) {
    size_t len = 0;
    uint16_t *text = native_text(p, &len);
    otfont_shape(s, p->font, text, len, out);
    free(text);
}

long native_edge_glyph(TexState *s, const Node *p, int side) {
    OtShaped sh;
    native_shape(s, p, &sh);
    long gid = -1;
    if (sh.count > 0) {
        if (side == 0) {
            gid = (long)sh.glyphs[0];
        } else {
            gid = (long)sh.glyphs[sh.count - 1];
        }
    }
    ot_shaped_free(&sh);
    return gid;
}

int32_t native_italic_correction(TexState *s, const Node *p) {
    if (native_is_glyph(p)) {
        return otfont_italic_correction(s, p->font, p->chr);
    }
    OtShaped sh;
    native_shape(s, p, &sh);
    int32_t ic = 0;
    if (sh.count > 0) {
        ic = otfont_italic_correction(s, p->font, sh.glyphs[sh.count - 1]) + otfont_letterspace(s->fonts[p->font]->ot);
    }
    ot_shaped_free(&sh);
    return ic;
}

/* ---- display ---- */

/* XeTeX's print_native_word: each character as print_char shows it, a high surrogate that is not half of a pair as "." */
static void print_native_word(TexState *s, const Node *p) {
    size_t len = 0;
    uint16_t *text = native_text(p, &len);
    size_t i = 0;
    while (i < len) {
        uint32_t c = text[i];
        if (c >= 0xD800 && c < 0xDC00) {
            if (i + 1 < len && text[i + 1] >= 0xDC00 && text[i + 1] < 0xE000) {
                c = 0x10000 + (c - 0xD800) * 1024 + ((uint32_t)text[i + 1] - 0xDC00);
                print_code(s, (int)c);
                i += 2;
                continue;
            }
            print_char(s, '.');
            i += 1;
            continue;
        }
        print_code(s, (int)c);
        i += 1;
    }
    free(text);
}

void native_show(TexState *s, const Node *p) {
    print_font_id(s, p->font);
    if (native_is_glyph(p)) {
        print_str(s, " glyph#");
        print_int(s, p->chr);
        return;
    }
    print_char(s, ' ');
    print_native_word(s, p);
}

void native_short_display(TexState *s, const Node *p) {
    if (native_is_glyph(p)) {
        print_str(s, "[]");
        return;
    }
    if (p->font != s->font_in_short_display) {
        print_font_id(s, p->font);
        print_char(s, ' ');
        s->font_in_short_display = p->font;
    }
    print_native_word(s, p);
}

/* ---- the main loop ---- */

static void adjust_space_factor(TexState *s, long chr) {
    long sfc = (long)cell_get(s, CELL(REGION_SFCODE, chr));
    NestFrame *f = CURF(s);
    if (sfc == 1000) {
        f->space_factor = 1000;
    } else if (sfc < 1000) {
        if (sfc > 0) {
            f->space_factor = sfc;
        }
    } else if (f->space_factor < 1000) {
        f->space_factor = 1000;
    } else {
        f->space_factor = sfc;
    }
}

/* A hyphen of a native word: the font's \hyphenchar, or with \XeTeXdashbreakstate an en or em dash. */
static bool is_hyphen(uint32_t c, long hyphen_char, bool dash_break) {
    if ((long)c == hyphen_char) {
        return true;
    }
    if (dash_break && (c == 0x2014 || c == 0x2013)) {
        return true;
    }
    return false;
}

/* The length up to and with the first hyphen of text[from..from+n), or n when it has none. */
static size_t fragment_length(const uint16_t *text, size_t from, size_t n, long hyphen_char, bool dash_break) {
    size_t h = 0;
    while (h < n && !is_hyphen(text[from + h], hyphen_char, dash_break)) {
        h += 1;
    }
    if (h < n) {
        h += 1;
    }
    return h;
}

/* XeTeX's main_ppp: the node before the tail, found from the head with the replacement text of each discretionary skipped; -1 for the
 * head itself. *inside is true when the walk ends on the tail (the tail is in a discretionary's replacement): XeTeX loops for ever
 * there, NuTeX takes it as "no node before". */
static long node_before_tail(const NodeVec *list, bool *inside) {
    long tail = (long)list->count - 1;
    long i = -1;
    *inside = false;
    while (i + 1 != tail) {
        if (i >= 0 && list->items[i]->type == N_DISC) {
            i += list->items[i]->subtype;
        }
        if (i == tail) {
            *inside = true;
            return i;
        }
        if (i > tail) {
            *inside = true;
            return i;
        }
        i += 1;
    }
    return i;
}

/* Whether the tail is a native word of font f that the new text joins (the node before it neither the head, a character nor a
 * discretionary). */
static bool joins_tail(const NodeVec *list, long f) {
    if (list->count == 0) {
        return false;
    }
    const Node *tail = list->items[list->count - 1];
    if (!native_is_word(tail) || tail->font != f) {
        return false;
    }
    bool inside = false;
    long before = node_before_tail(list, &inside);
    if (inside || before < 0) {
        return false;
    }
    const Node *b = list->items[before];
    if (b->type == N_CHAR || b->type == N_DISC) {
        return false;
    }
    return true;
}

/* Replaces the tail (a native word) by a native word of its text followed by `len` units of `text`. */
static void join_tail(TexState *s, long f, const uint16_t *text, size_t len) {
    NodeVec *list = &CURF(s)->list;
    Node *tail = list->items[list->count - 1];
    size_t old_len = 0;
    uint16_t *old = native_text(tail, &old_len);
    uint16_t *both = xmalloc(2 * (old_len + len) + 2);
    memcpy(both, old, 2 * old_len);
    memcpy(both + old_len, text, 2 * len);
    free(old);
    Node *joined = native_word_new(s, f, both, old_len + len);
    free(both);
    /* (the new node takes the place of the old one, and with it the old one's column) */
    node_release(tail);
    list->items[list->count - 1] = joined;
}

static void append_word(TexState *s, long f, const uint16_t *text, size_t len, uint32_t col) {
    tail_append(s, native_word_new(s, f, text, len));
    NodeVec *list = &CURF(s)->list;
    sync_col_set(s, (uint32_t)(list->count - 1), col);
}

bool native_chars(TexState *s, uint32_t first_col) {
    if (cell_get(s, CELL(REGION_INT, INT_XETEXINTERWORDSPACESHAPING)) > 0) {
        tex_unsupported(s, "\\XeTeXinterwordspaceshaping above zero (spaces shaped with the words of a native font)");
    }
    long f = cur_font(s);
    if (s->mode > 0 && cur_lang_value(s) != CURF(s)->clang) {
        fix_language(s);
    }
    long hyphen_char = (long)cell_get(s, FONTPAR_CELL(f, FP_HYPHEN));
    bool dash_break = cell_get(s, CELL(REGION_INT, INT_XETEXDASHBREAKSTATE)) > 0;
    U16 text = {0};
    size_t main_h = 0;
    bool is_hyph = false;
    long prev_class = CHAR_CLASS_MAX;           /* (\XeTeXinterchartoks: the run begins at a boundary) */
    long space_class = 0;
    bool inserted = false;                      /* tokens of \XeTeXinterchartoks were put before the token that ended the run */
    for (;;) {
        adjust_space_factor(s, s->cur_chr);
        if (xetex_interchar_char(s, &prev_class, &space_class)) {
            inserted = true;
            break;
        }
        u16_put_usv(&text, (uint32_t)s->cur_chr);
        is_hyph = is_hyphen((uint32_t)s->cur_chr, hyphen_char, dash_break);
        if (main_h == 0 && is_hyph) {
            main_h = text.n;
        }
        get_next(s);
        if (is_char_cmd(s->cur_cmd)) {
            continue;
        }
        s->draft_fetch = s->draft;
        x_token(s);
        if (is_char_cmd(s->cur_cmd)) {
            continue;
        }
        if (s->cur_cmd == CMD_CHAR_NUM) {
            scan_char_num(s);
            s->cur_chr = s->cur_val;
            continue;
        }
        inserted = xetex_interchar_post(s, &prev_class, space_class);
        break;
    }
    if (text.n == 0) {
        free(text.data);
        return !inserted;
    }
    Teckit *mapping = otfont_mapping(s->fonts[f]->ot);
    if (mapping != NULL) {
        size_t n = 0;
        uint16_t *mapped = teckit_map(mapping, text.data, text.n, &n);
        free(text.data);
        text.data = mapped;
        text.n = n;
        text.cap = n;
        main_h = 0;
        for (size_t i = 0; i < n; ++i) {
            if (is_hyphen(mapped[i], hyphen_char, dash_break)) {
                main_h = i + 1;
                break;
            }
        }
    }
    if (cell_get(s, CELL(REGION_INT, INT_TRACINGLOSTCHARS)) > 0) {
        for (size_t i = 0; i < text.n; ++i) {
            uint32_t c = text.data[i];
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.n) {
                c = 0x10000 + (c - 0xD800) * 1024 + ((uint32_t)text.data[i + 1] - 0xDC00);
                i += 1;
            }
            lost_char(s, f, c);
        }
    }
    size_t main_k = text.n;
    NodeVec *list = &CURF(s)->list;
    if (s->mode == HMODE_ID) {
        size_t at = 0;
        bool first = true;
        do {
            if (main_h == 0) {
                main_h = main_k;
            }
            if (first && joins_tail(list, f)) {
                join_tail(s, f, text.data + at, main_h);
            } else {
                append_word(s, f, text.data + at, main_h, first_col);
            }
            first = false;
            first_col = SYNC_COL_NONE;
            at += main_h;
            main_k -= main_h;
            main_h = fragment_length(text.data, at, main_k, hyphen_char, dash_break);
            if (main_k > 0 || is_hyph) {
                tail_append(s, node_new(&s->nodes, N_DISC));
            }
        } while (main_k != 0);
    } else {
        /* restricted horizontal mode: no breaks, so no discretionaries */
        if (joins_tail(list, f)) {
            join_tail(s, f, text.data, text.n);
        } else {
            append_word(s, f, text.data, text.n, first_col);
        }
    }
    free(text.data);
    return !inserted;
}

/* Where the chain of native words that hpack merges into the word at items[i] ends (XeTeX's "Incorporate a whatsit node into an
 * hbox"): the words of its font that follow it, directly or each after one discretionary. `k` is what is left of the replace count
 * of the discretionary before it: a word in the replacement text of one is not merged. */
static size_t chain_end(Node *const *items, size_t count, size_t i, int k) {
    size_t at = i + 1;
    if (k > 0) {
        return at;
    }
    long f = items[i]->font;
    while (at < count) {
        const Node *pp = items[at];
        if (native_is_word(pp) && pp->font == f) {
            at += 1;
            continue;
        }
        if (pp->type == N_DISC && at + 1 < count && native_is_word(items[at + 1]) && items[at + 1]->font == f) {
            at += 2;
            continue;
        }
        break;
    }
    return at;
}

Node *native_merge_chain(TexState *s, Node *const *items, size_t count, size_t i, int k, size_t *end) {
    *end = chain_end(items, count, i, k);
    if (*end == i + 1) {
        return NULL;
    }
    U16 text = {0};
    for (size_t j = i; j < *end; ++j) {
        if (!native_is_word(items[j])) {
            continue;                       /* (a discretionary between two pieces: it goes) */
        }
        size_t len = 0;
        uint16_t *piece = native_text(items[j], &len);
        for (size_t u = 0; u < len; ++u) {
            u16_put(&text, piece[u]);
        }
        free(piece);
    }
    Node *merged = native_word_new(s, items[i]->font, text.data, text.n);
    free(text.data);
    return merged;
}
