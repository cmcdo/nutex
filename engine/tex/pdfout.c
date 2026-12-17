/* Shipped pages as effects, and the PDF writer (pdfout.h). */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "font.h"
#include "pdfotf.h"
#include "otfont.h"
#include "t1subset.h"
#include "tounicode.h"
#include "pdfpk.h"
#include "glyphs.h"
#include "pagefiles.h"
#include "pdfimage.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <sys/uio.h>

/* A Type 1 font as the PDF needs it, found through pdftex.map (the TeX tree) or among the outlines built into the binary. */
typedef struct {
    char *tfm;                  /* the TFM name */
    char *psname;               /* the PostScript name from the map line */
    uint8_t *program;           /* the .pfb file */
    size_t program_len;
    char *enc_names[256];       /* the .enc file's glyph names, or all NULL for the font's own encoding */
    bool has_enc;
    char *enc_name;             /* the name of the .enc file (fonts that name the same file share the encoding they write) */
    char *enc_path;             /* where the .enc file was found, for the log */
    char *builtin_names[256];   /* the glyph names of the program's own /Encoding (a font that names no .enc file) */
    char *pfb_name;             /* the name of the .pfb file, for messages */
    char *pfb_path;             /* where it was found, for the log's list of font files */
    bool full;                  /* the map line has <<: the whole program is embedded */
    int bbox[4];
    double angle;
    double slant, extend;       /* SlantFont and ExtendFont of the map line (0 and 1 when there are none) */
    bool ok;
    char *why;                  /* when not ok: what was missing */
} PdfFont;

static const char *char_glyph_name(const PdfFont *pf, int code);

struct PdfCache;
static void cache_free(struct PdfCache *c);
/* the pages a `nutex serve` client shows (below, roadmap 5.67) */
struct PageView;
static struct PageView *g_view;
static void view_shipped(TexState *s);
static void view_state_gone(const TexState *s);

struct PdfState {
    PdfItem **items;
    size_t count, cap;
    size_t pages;
    PdfFont *fonts;             /* identity data: one entry per TFM name met so far */
    size_t nfonts, fonts_cap;
    TreeIndex *map_tree, *type1_tree, *enc_tree, *pk_tree;
    PkTable *pk_table;          /* the PK files of the bitmap fonts (pdfpk.h) */
    char *map_text;             /* pdftex.map, read again when packages were fetched since (tree_generation) */
    char *map_path;             /* where it was found, for the log */
    size_t map_len;
    size_t *map_index;          /* the offsets of the lines of map_text that have a TFM name, sorted by the name (map_default_has) */
    size_t map_index_count;
    struct MapPsCache *map_ps_cache;
    bool map_read;
    unsigned long map_generation;
    struct PdfCache *cache;
    PdfStats stats;
    /* derived from the format's \pdfglyphtounicode map (s->glyph_map, fixed once the format is loaded): the entries sorted by name,
     * pointing into it; rebuilt when the map is a different one */
    GlyphEntry *glyph_format;
    size_t glyph_format_count;
    const uint8_t *glyph_format_source;
    size_t glyph_format_source_length;
};

static struct PdfState *pdf_state(TexState *s) {
    if (!s->pdf) s->pdf = xcalloc(1, sizeof *s->pdf);
    return s->pdf;
}

/* A destination of a page or a name one of its links goes to (item_names): the operation, the name (a copy in `keys`, so that the
 * names of a file are read from a few places; null_key: the item has no text, so the name is empty and was never written), the
 * name's hash (it only narrows a search in a NameSet) and, for a destination, its array after "[N 0 R " in `arrays` (it depends on
 * the page and the operation alone). */
typedef struct {
    uint32_t op;
    uint32_t key_off, klen;
    bool null_key;
    uint64_t hash;
    uint32_t array_off, array_len;
} ItemName;

/* The links of a page that name a destination are kept once per name, in the order of their first link: the names are looked up in
 * that order and a name met again changes nothing (it is found). A page with more distinct names than LINK_NAMES_DISTINCT keeps the
 * rest as they come (the scan for an equal name is bounded). */
enum { LINK_NAMES_DISTINCT = 64 };

struct PdfItemNames {
    ItemName *dests;
    size_t ndests;
    ItemName *links;
    size_t nlinks;
    bool bad_link;                  /* a link whose text has no SOH (never made by \\pdfstartlink) */
    uint8_t *arrays;
    uint8_t *keys;
};

static void item_names_free(struct PdfItemNames *n) {
    if (n == NULL) {
        return;
    }
    free(n->dests);
    free(n->links);
    free(n->arrays);
    free(n->keys);
    free(n);
}

PdfItem *pdf_item_new(int kind) {
    PdfItem *it = xcalloc(1, sizeof *it);
    it->refs = 1;
    it->kind = kind;
    return it;
}

PdfItem *pdf_item_retain(PdfItem *item) {
    ++item->refs;
    return item;
}

static void far_unregister(PdfItem *it);
static bool far_registered(const PdfItem *it);

void pdf_item_release(PdfItem *item) {
    if (!item || --item->refs != 0) return;
    if (item->far_ref.file != 0) {
        if (far_registered(item)) {
            far_unregister(item);           /* (an item of a session whose load failed was never on the list) */
        }
        store_forget(&item->far_ref);
    }
    free(item->full_pos);
    free(item->packed);
    free(item->rows);
    free(item->ops);
    free(item->fonts);
    free(item->font_chars);
    free(item->font_glyphs);
    free(item->ref_ops);
    item_names_free(item->names);
    free(item->text);
    free(item->blob);
    free(item->sync);
    free(item->gcodes);
    free(item->gx);
    free(item);
}

void pdf_item_trim_gcodes(PdfItem *it, bool keep) {
    if (!keep || it->ngcodes == 0) {
        free(it->gcodes);
        free(it->gx);
        it->gcodes = NULL;
        it->ngcodes = 0;
        it->gx = NULL;
        it->ngx = 0;
        return;
    }
    it->gcodes = xrealloc(it->gcodes, (it->ngcodes + 3) / 4);
    if (it->ngx > 0) {
        it->gx = xrealloc(it->gx, 2 * it->ngx * sizeof *it->gx);
    }
}

void pdf_item_set_sync(PdfItem *it, PdfSync *sync, size_t n) {
    free(it->sync);
    it->sync = NULL;
    it->nsync = 0;
    if (n == 0) {
        free(sync);
        return;
    }
    it->sync = xrealloc(sync, n * sizeof *sync);
    it->nsync = n;
}

POp *pdf_item_op(PdfItem *item) {
    item->ops = xgrow(item->ops, &item->cap, item->nops + 1, sizeof *item->ops, 64);
    POp *op = &item->ops[item->nops++];
    memset(op, 0, sizeof *op);
    return op;
}

uint32_t pdf_item_text(PdfItem *item, const uint8_t *bytes, size_t length) {
    if (item->ntext + length + 1 > item->tcap) {
        item->tcap = (item->ntext + length + 1) * 2;
        item->text = xrealloc(item->text, item->tcap);
    }
    uint32_t off = (uint32_t)item->ntext;
    if (length) memcpy(item->text + item->ntext, bytes, length);
    item->ntext += length;
    return off;
}

static bool short_glyph(const POp *p) {
    return p->kind == PO_CHAR && !(p->mode || p->w || p->h || p->d || p->m || p->off || p->len);
}

void pdf_item_pack(PdfItem *it) {
    if (it->packed || it->nops < PDF_PACK_MIN_OPS || it->nops > INT32_MAX) {
        return;
    }
    size_t rows = 0, full = 0;
    struct GlyphRow row = {0};
    for (size_t i = 0; i < it->nops; ++i) {
        const POp *p = &it->ops[i];
        if (!short_glyph(p)) {
            ++full;
        } else if (!rows || p->font != row.font || p->y != row.y) {
            row = (struct GlyphRow){p->font, p->y};
            ++rows;
        }
    }
    if (rows > UINT16_MAX || full >= it->nops / 2) {
        return;
    }
    it->packed = xmalloc(it->nops * sizeof *it->packed);
    it->rows = xmalloc(rows * sizeof *it->rows);
    POp *exceptions = NULL;
    if (full) {
        exceptions = xmalloc(full * sizeof *exceptions);
    }
    for (size_t i = 0; i < it->nops; ++i) {
        const POp *p = &it->ops[i];
        if (!short_glyph(p)) {
            it->packed[i] = (struct PackedOp){(int32_t)it->nfull, UINT16_MAX, 0};
            exceptions[it->nfull++] = *p;
        } else {
            if (!it->nrows || p->font != row.font || p->y != row.y) {
                row = (struct GlyphRow){p->font, p->y};
                it->rows[it->nrows++] = row;
            }
            it->packed[i] = (struct PackedOp){p->x, (uint16_t)(it->nrows - 1), p->code};
        }
    }
    free(it->ops);
    it->ops = exceptions;
    it->cap = 0;
}

static bool ops_equal(const PdfItem *a, const PdfItem *b) {
    if (a->packed && b->packed) {
        return a->nrows == b->nrows && a->nfull == b->nfull &&
               !memcmp(a->packed, b->packed, a->nops * sizeof *a->packed) &&
               !memcmp(a->rows, b->rows, a->nrows * sizeof *a->rows) &&
               (!a->nfull || !memcmp(a->ops, b->ops, a->nfull * sizeof *a->ops));
    }
    for (size_t i = 0; i < a->nops; ++i) {
        if (memcmp(PDF_OP(a, i), PDF_OP(b, i), sizeof(POp))) {
            return false;
        }
    }
    return true;
}

bool pdf_item_equal(const PdfItem *a, const PdfItem *b) {
    if (a == b) return true;
    if (a->kind != b->kind || a->ntext != b->ntext || a->nops != b->nops) return false;
    /* (a far item's glyphs are read back to be compared: which items are in RAM is not part of what they are) */
    if (a->far && !pdf_item_need((PdfItem *)a)) {
        return false;
    }
    if (b->far && !pdf_item_need((PdfItem *)b)) {
        return false;
    }
    if (a->ntext && memcmp(a->text, b->text, a->ntext)) return false;
    if (a->kind != PI_PAGE) {
        if (a->kind == PI_INFO || a->kind == PI_CATALOG || a->kind == PI_NAMES || a->kind == PI_TRAILER || a->kind == PI_GLYPHUNI) return true;
        if (a->num != b->num || a->flags != b->flags || a->blob_len != b->blob_len || memcmp(a->bbox, b->bbox, sizeof a->bbox)) return false;
        if (a->compress != b->compress) {
            return false;                   /* (the level a form or an \immediate stream object is deflated by) */
        }
        if (a->num2 != b->num2) {
            return false;                   /* (an image's mask or copied objects, a form's group object) */
        }
        if (a->attr_off != b->attr_off || a->attr_len != b->attr_len || a->res_off != b->res_off || a->res_len != b->res_len) return false;
        if (a->blob_len && memcmp(a->blob, b->blob, a->blob_len)) return false;
        return ops_equal(a, b);
    }
    if (a->width != b->width || a->height != b->height || a->h_origin != b->h_origin || a->v_origin != b->v_origin ||
        a->compress != b->compress || a->minor != b->minor || memcmp(a->count, b->count, sizeof a->count))
        return false;
    if (a->num2 != b->num2) {
        return false;                       /* (the page's /Group) */
    }
    if (a->nsync != b->nsync) {
        return false;
    }
    if (a->nsync > 0 && memcmp(a->sync, b->sync, a->nsync * sizeof *a->sync) != 0) {
        return false;
    }
    if (a->ngcodes != b->ngcodes || a->ngx != b->ngx) {
        return false;
    }
    if (a->ngcodes > 0 && memcmp(a->gcodes, b->gcodes, (a->ngcodes + 3) / 4) != 0) {
        return false;
    }
    if (a->ngx > 0 && memcmp(a->gx, b->gx, 2 * a->ngx * sizeof *a->gx) != 0) {
        return false;
    }
    return ops_equal(a, b);
}

void pdf_push(TexState *s, PdfItem *item) {
    struct PdfState *p = pdf_state(s);
    p->items = xgrow(p->items, &p->cap, p->count + 1, sizeof *p->items, 16);
    p->items[p->count++] = pdf_item_retain(item);
    if (item->kind == PI_PAGE) {
        ++p->pages;
        if (g_view != NULL) {
            view_shipped(s);
        }
    }
    pdf_item_release(item);
}

void pdf_ship(TexState *s, PdfItem *item) {
    pdf_item_pack(item);
    rec_vop_item(s, item);
    pdf_push(s, item);
}

void pdf_pop(TexState *s) {
    struct PdfState *p = pdf_state(s);
    if (!p->count) return;
    PdfItem *item = p->items[--p->count];
    if (item->kind == PI_PAGE) --p->pages;
    pdf_item_release(item);
}

size_t pdf_page_count(const TexState *s) { return s->pdf ? s->pdf->pages : 0; }

PdfItem *const *pdf_items(const TexState *s, size_t *count) {
    if (s->pdf == NULL) {
        *count = 0;
        return NULL;
    }
    *count = s->pdf->count;
    return s->pdf->items;
}

void pdf_free(TexState *s) {
    view_state_gone(s);
    vf_cache_free(s->vf_cache);
    s->vf_cache = NULL;
    if (!s->pdf) return;
    for (size_t i = 0; i < s->pdf->count; ++i) pdf_item_release(s->pdf->items[i]);
    free(s->pdf->items);
    for (size_t i = 0; i < s->pdf->nfonts; ++i) {
        PdfFont *f = &s->pdf->fonts[i];
        free(f->tfm); free(f->psname); free(f->program); free(f->why); free(f->enc_name); free(f->enc_path); free(f->pfb_name); free(f->pfb_path);
        for (int k = 0; k < 256; ++k) {
            free(f->enc_names[k]);
            free(f->builtin_names[k]);
        }
    }
    free(s->pdf->fonts);
    tree_free(s->pdf->map_tree); tree_free(s->pdf->type1_tree); tree_free(s->pdf->enc_tree); tree_free(s->pdf->pk_tree);
    pk_table_free(s->pdf->pk_table);
    free(s->pdf->map_text);
    free(s->pdf->map_path);
    free(s->pdf->map_index);
    free(s->pdf->map_ps_cache);
    cache_free(s->pdf->cache);
    free(s->pdf->glyph_format);
    free(s->pdf);
    s->pdf = NULL;
}

/* ---- fonts: pdftex.map, outlines ---- */

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <zlib.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>


/* Reads pdftex.map, and again when packages were fetched since: the fetched tree's pdftex.map is made from the map files of the
 * packages present (texlive.c), and the line of every font looked up before is the same in the new one. */
static void map_read(TexState *s, struct PdfState *p) {
    if (p->map_read && p->map_generation == tree_generation()) {
        return;
    }
    free(p->map_text);
    free(p->map_path);
    free(p->map_index);
    free(p->map_ps_cache);
    p->map_ps_cache = NULL;
    p->map_text = NULL;
    p->map_path = NULL;
    p->map_index = NULL;
    p->map_index_count = 0;
    p->map_len = 0;
    char *path = tree_find_in(s, &p->map_tree, "fonts/map", "pdftex.map");
    p->map_read = true;
    p->map_generation = tree_generation();
    if (!path) return;
    uint8_t *data;
    size_t length;
    if (file_read_all(path, &data, &length)) { p->map_text = (char *)data; p->map_len = length; }
    p->map_path = path;
}

/* The line for tfm among the lines that \\pdfmapfile and \\pdfmapline added, replaced or removed, as pdf_map_accept kept them: the
 * newest item that names tfm decides, and in it the last line that does. *named is set when an item names it (a removal leaves no
 * line then). */
static bool map_line_items(struct PdfState *p, const char *tfm, char *line, size_t cap, bool *named) {
    size_t n = strlen(tfm);
    *named = false;
    for (size_t i = p->count; i-- > 0;) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_MAP) {
            continue;
        }
        const char *text = (const char *)it->text;
        const char *end = text + it->ntext;
        const char *found = NULL;
        const char *found_end = NULL;
        for (const char *q = text; q < end;) {
            const char *eol = memchr(q, '\n', (size_t)(end - q));
            if (eol == NULL) {
                eol = end;
            }
            /* (a removal may be the name alone) */
            if ((size_t)(eol - q) >= n && !memcmp(q, tfm, n) && (q + n == eol || q[n] == ' ' || q[n] == '\t' || q[n] == '\r')) {
                found = q;
                found_end = eol;
            }
            q = eol + 1;
        }
        if (found == NULL) {
            continue;
        }
        *named = true;
        if (it->flags == 1) {
            return false;
        }
        size_t len = (size_t)(found_end - found);
        if (len >= cap) {
            len = cap - 1;
        }
        memcpy(line, found, len);
        line[len] = 0;
        return true;
    }
    return false;
}

/* One map line as pdfTeX's font replacement sees it (mapfile.c, the ps_tree): its PostScript name, the font file it embeds (a Type 1
 * file, "<name" or "<<name") and SlantFont and ExtendFont in thousandths. False when the line gives no such file or no PostScript
 * name. */
static bool map_line_outline(const char *line, size_t length, char *ps_name, size_t ps_cap, char *file, size_t file_cap, long *slant,
                             long *extend) {
    char copy[1024];
    if (length >= sizeof copy) {
        return false;
    }
    memcpy(copy, line, length);
    copy[length] = 0;
    ps_name[0] = 0;
    file[0] = 0;
    *slant = 0;
    *extend = 0;
    char *save = NULL;
    char *tok = strtok_r(copy, " \t\r", &save);
    if (tok == NULL) {
        return false;
    }
    tok = strtok_r(NULL, " \t\r", &save);
    if (tok == NULL || tok[0] == '<' || tok[0] == '"') {
        return false;
    }
    snprintf(ps_name, ps_cap, "%s", tok);
    bool in_quote = false;
    double last_number = 0;
    bool carried = false;
    for (tok = strtok_r(NULL, " \t\r", &save); tok != NULL; tok = strtok_r(NULL, " \t\r", &save)) {
        if (in_quote || tok[0] == '"') {
            const char *word = tok;
            if (word[0] == '"' && !in_quote) {
                word += 1;
                in_quote = true;
            }
            size_t n = strlen(word);
            bool closes = n > 0 && word[n - 1] == '"';
            char plain[64];
            snprintf(plain, sizeof plain, "%s", word);
            if (closes) {
                plain[strlen(plain) - 1] = 0;
            }
            if (strcmp(plain, "SlantFont") == 0) {
                *slant = lround(last_number * 1000.0);
            } else if (strcmp(plain, "ExtendFont") == 0) {
                *extend = lround(last_number * 1000.0);
            } else if (plain[0] == '-' || plain[0] == '.' || (plain[0] >= '0' && plain[0] <= '9')) {
                last_number = atof(plain);
            }
            if (closes) {
                in_quote = false;
            }
            continue;
        }
        const char *name = tok;
        bool embed = carried;
        carried = false;
        bool encoding_only = false;
        if (name[0] == '<') {
            embed = true;
            name += 1;
            if (name[0] == '[') {
                encoding_only = true;
                name += 1;
            } else if (name[0] == '<') {
                name += 1;
            }
        }
        if (name[0] == 0) {
            carried = embed && !encoding_only;
            continue;
        }
        size_t n = strlen(name);
        if (encoding_only || (n > 4 && strcasecmp(name + n - 4, ".enc") == 0)) {
            continue;
        }
        if (!embed) {
            continue;
        }
        if (n > 4 && (strcasecmp(name + n - 4, ".pfb") == 0 || strcasecmp(name + n - 4, ".pfa") == 0)) {
            snprintf(file, file_cap, "%s", name);
        } else if (strchr(name, '.') == NULL) {
            snprintf(file, file_cap, "%s.pfb", name);
        } else {
            return false;               /* (TrueType or OpenType: not in the ps_tree) */
        }
    }
    if (*extend == 1000) {
        *extend = 0;                    /* (pdfTeX keeps no extension for ExtendFont 1) */
    }
    return file[0] != 0;
}

/* pdfTeX's lookup_fontmap for the font replacement of an included PDF (pdftoepdf.cc, copyFont): the map line whose PostScript name is
 * the font's /BaseFont (its subset tag and a -Slant_ or -Extend_ suffix taken off; the suffixes must match the line's SlantFont and
 * ExtendFont) and whose Type 1 font file is in the tree. The lines \pdfmapfile and \pdfmapline added are looked at after pdftex.map.
 * True with the key of its font descriptor in `key`: the file, the slant and the extend. */
bool pdf_font_replacement(TexState *s, const char *base, size_t base_length, char *key, size_t key_cap) {
    struct PdfState *p = pdf_state(s);
    map_read(s, p);
    char name[256];
    if (base_length >= sizeof name) {
        return false;
    }
    memcpy(name, base, base_length);
    name[base_length] = 0;
    char *ps = name;
    if (strlen(ps) > 7) {
        int upper = 0;
        while (upper < 6 && ps[upper] >= 'A' && ps[upper] <= 'Z') {
            upper += 1;
        }
        if (upper == 6 && ps[6] == '+') {
            ps += 7;
        }
    }
    long want_slant = 0;
    long want_extend = 0;
    char *suffix = strstr(ps, "-Slant_");
    if (suffix != NULL) {
        char *end = NULL;
        long value = strtol(suffix + 7, &end, 10);
        if (end != suffix + 7 && *end == 0) {
            want_slant = value;
            *suffix = 0;
        } else if (end != suffix + 7 && strncmp(end, "-Extend_", 8) == 0) {
            char *end2 = NULL;
            long value2 = strtol(end + 8, &end2, 10);
            if (end2 != end + 8 && *end2 == 0) {
                want_slant = value;
                want_extend = value2;
                *suffix = 0;
            }
        }
    } else {
        suffix = strstr(ps, "-Extend_");
        if (suffix != NULL) {
            char *end = NULL;
            long value = strtol(suffix + 8, &end, 10);
            if (end != suffix + 8 && *end == 0) {
                want_extend = value;
                *suffix = 0;
            }
        }
    }
    const char *texts[2] = {p->map_text, NULL};
    size_t lengths[2] = {p->map_len, 0};
    for (size_t pass = 0; pass < 1 + p->count; ++pass) {
        const char *text = NULL;
        size_t length = 0;
        if (pass == 0) {
            text = texts[0];
            length = lengths[0];
        } else {
            const PdfItem *it = p->items[pass - 1];
            if (it->kind != PI_MAP || it->flags == 1) {
                continue;
            }
            text = (const char *)it->text;
            length = it->ntext;
        }
        if (text == NULL) {
            continue;
        }
        const char *end = text + length;
        for (const char *q = text; q < end;) {
            const char *eol = memchr(q, '\n', (size_t)(end - q));
            if (eol == NULL) {
                eol = end;
            }
            size_t line_length = (size_t)(eol - q);
            const char *found = NULL;
            if (line_length > 0 && q[0] != '%' && q[0] != '#') {
                size_t ps_length = strlen(ps);
                for (size_t at = 0; found == NULL && ps_length > 0 && at + ps_length <= line_length; ++at) {
                    if (memcmp(q + at, ps, ps_length) == 0) {
                        found = q + at;
                    }
                }
            }
            if (found != NULL) {
                char line_ps[256];
                char file[256];
                long slant = 0;
                long extend = 0;
                if (map_line_outline(q, line_length, line_ps, sizeof line_ps, file, sizeof file, &slant, &extend) &&
                    strcmp(line_ps, ps) == 0 && slant == want_slant && extend == want_extend) {
                    char why[1024];
                    why[0] = 0;
                    if (tree_probe(&p->type1_tree, "fonts/type1", file, why, sizeof why) == TREE_FOUND) {
                        snprintf(key, key_cap, "%s %ld %ld", file, slant, extend);
                        return true;
                    }
                }
            }
            q = eol + 1;
        }
    }
    return false;
}

/* The map line of a TFM name: its tokens. Returns false when there is none. */
static bool map_line(struct PdfState *p, const char *tfm, char *line, size_t cap) {
    if (!p->map_text) return false;
    size_t n = strlen(tfm);
    const char *text = p->map_text, *end = text + p->map_len;
    for (const char *q = text; q < end;) {
        const char *eol = memchr(q, '\n', (size_t)(end - q));
        if (!eol) eol = end;
        if ((size_t)(eol - q) > n && !memcmp(q, tfm, n) && (q[n] == ' ' || q[n] == '\t')) {
            size_t len = (size_t)(eol - q);
            if (len >= cap) len = cap - 1;
            memcpy(line, q, len);
            line[len] = 0;
            return true;
        }
        q = eol + 1;
    }
    return false;
}

/* ---- \pdfmapfile and \pdfmapline as pdfTeX reads them (mapfile.c, process_map_item and avl_do_entry) ---- */

static bool map_is_comment(char c) {
    return c == '\n' || c == '\r' || c == '*' || c == '#' || c == ';' || c == '%';
}

/* The length of the TFM name at the start of a map line that ends at `end` (0 for a comment or an empty line). */
static size_t map_tfm_length(const char *line, const char *end) {
    if (line >= end || map_is_comment(line[0])) {
        return 0;
    }
    size_t n = 0;
    while (line + n < end && line[n] != ' ' && line[n] != '\t' && line[n] != '\r' && line[n] != '\n') {
        n += 1;
    }
    return n;
}

static int map_name_compare(const char *a, size_t na, const char *b, size_t nb) {
    size_t n = na;
    if (nb < n) {
        n = nb;
    }
    int c = memcmp(a, b, n);
    if (c != 0) {
        return c;
    }
    if (na < nb) {
        return -1;
    }
    if (na > nb) {
        return 1;
    }
    return 0;
}

/* (qsort's comparison has no context: the map being sorted, set around the call) */
static const char *map_sort_text;
static const char *map_sort_end;
static int map_index_order(const void *a, const void *b) {
    size_t x = *(const size_t *)a;
    size_t y = *(const size_t *)b;
    const char *line_x = map_sort_text + x;
    const char *line_y = map_sort_text + y;
    int c = map_name_compare(line_x, map_tfm_length(line_x, map_sort_end), line_y, map_tfm_length(line_y, map_sort_end));
    if (c != 0) {
        return c;
    }
    if (x < y) {
        return -1;
    }
    if (x > y) {
        return 1;
    }
    return 0;
}

/* Whether pdftex.map has a line for the name: an index of its lines by name, made the first time. */
static bool map_default_has(struct PdfState *p, const char *tfm, size_t n) {
    if (p->map_text == NULL) {
        return false;
    }
    const char *text = p->map_text;
    const char *end = text + p->map_len;
    if (p->map_index == NULL) {
        size_t count = 0;
        for (const char *q = text; q < end;) {
            const char *eol = memchr(q, '\n', (size_t)(end - q));
            if (eol == NULL) {
                eol = end;
            }
            if (map_tfm_length(q, eol) > 0) {
                count += 1;
            }
            q = eol + 1;
        }
        p->map_index = xmalloc((count + 1) * sizeof *p->map_index);
        p->map_index_count = 0;
        for (const char *q = text; q < end;) {
            const char *eol = memchr(q, '\n', (size_t)(end - q));
            if (eol == NULL) {
                eol = end;
            }
            if (map_tfm_length(q, eol) > 0) {
                p->map_index[p->map_index_count] = (size_t)(q - text);
                p->map_index_count += 1;
            }
            q = eol + 1;
        }
        map_sort_text = text;
        map_sort_end = end;
        qsort(p->map_index, p->map_index_count, sizeof *p->map_index, map_index_order);
        map_sort_text = NULL;
        map_sort_end = NULL;
    }
    size_t low = 0;
    size_t high = p->map_index_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const char *line = text + p->map_index[middle];
        int c = map_name_compare(line, map_tfm_length(line, end), tfm, n);
        if (c == 0) {
            return true;
        }
        if (c < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return false;
}

static uint32_t map_seen_bucket(const char *tfm, size_t n) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        hash = (hash ^ (uint8_t)tfm[i]) * 1099511628211ull;
    }
    return PS_MAPSEEN_BASE + (uint32_t)(hash % PS_MAPSEEN_BUCKETS);
}

/* Whether the name has an entry now: what the newest \pdfmapfile or \pdfmapline that named it left, else pdftex.map if it was read. */
static bool map_has_entry(TexState *s, struct PdfState *p, const char *tfm, size_t n) {
    uint32_t root = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, map_seen_bucket(tfm, n)));
    for (uint32_t id = root; id != 0;) {
        const HyphNode *entry = ident_node(s, id);
        if (entry->length == n && memcmp(entry->data, tfm, n) == 0) {
            return entry->lang != 0;
        }
        id = entry->parent;
    }
    if (cell_get(s, CELL(REGION_PSEUDO, PS_MAP_LOADED)) != 1) {
        return false;
    }
    return map_default_has(p, tfm, n);
}

static void map_set_entry(TexState *s, const char *tfm, size_t n, bool present) {
    uint32_t bucket = map_seen_bucket(tfm, n);
    uint32_t root = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, bucket));
    int flags = 0;
    if (present) {
        flags = 1;
    }
    uint32_t next = ident_intern(s, root, HK_MAP_SEEN_, flags, (const uint8_t *)tfm, n);
    cell_set(s, CELL(REGION_PSEUDO, bucket), next, true);
}

/* pdfTeX's in_use of a map entry: a font of the name has been put on a page (its first use looked the entry up). */
static bool map_in_use(TexState *s, const char *tfm, size_t n) {
    long next = (long)cell_get(s, CELL(REGION_PSEUDO, PS_PDF_USED_TOP));
    while (next != 0) {
        long font = next - 1;
        if (font < 0 || (size_t)font >= s->nfonts) {
            tex_fatal(s, "This can't happen (font chain)");
        }
        next = (long)cell_get(s, FONTEXP_CELL(font, FX_PDF_USED)) - 1;
        const char *name = font_of(s, font)->name;
        if (strlen(name) == n && memcmp(name, tfm, n) == 0) {
            return true;
        }
    }
    return false;
}

/* pdftex_warn: two new lines, the program and the file being read, the message; it leaves the history alone. */
static void map_warn(TexState *s, const char *file, const char *before, const char *tfm, size_t n, const char *after) {
    print_ln(s);
    print_ln(s);
    print_str(s, "pdfTeX warning: pdftex");
    if (file != NULL) {
        print_str(s, " (file ");
        for (const char *q = file; *q != 0; ++q) {
            print_code(s, (uint8_t)*q);
        }
        print_str(s, ")");
    }
    print_str(s, ": ");
    print_str(s, before);
    for (size_t i = 0; i < n; ++i) {
        print_code(s, (uint8_t)tfm[i]);
    }
    print_str(s, after);
    print_ln(s);
}

/* pdftex.map is read before the first \pdfmapfile or \pdfmapline, unless that one has no prefix: then it never is. */
void pdf_map_begin(TexState *s, bool flush_default) {
    if (cell_get(s, CELL(REGION_PSEUDO, PS_MAP_LOADED)) != 0) {
        return;
    }
    if (flush_default) {
        cell_set(s, CELL(REGION_PSEUDO, PS_MAP_LOADED), 2, true);
        return;
    }
    cell_set(s, CELL(REGION_PSEUDO, PS_MAP_LOADED), 1, true);
    pdf_announce_map(s);
}

/* A map file that is not in the tree: pdfTeX warns, naming the file asked for, and goes on. */
void pdf_map_missing(TexState *s, const char *name) {
    map_warn(s, name, "cannot open font map file", "", 0, "");
}

/* The lines of a \pdfmapfile or \pdfmapline (after pdf_map_begin), taken or refused at once as pdfTeX's avl_do_entry does: an
 * addition (mode 0) of a name that has an entry is refused with a warning (unless \pdfsuppresswarningdupmap), a replacement (2) or
 * removal (1) of an entry a page has used likewise. The item gets the lines taken. `path` names the file read, for the log, or is
 * NULL for \pdfmapline. */
void pdf_map_accept(TexState *s, PdfItem *item, int mode, const char *path, const uint8_t *text, size_t length) {
    struct PdfState *p = pdf_state(s);
    map_read(s, p);
    if (path != NULL) {
        print_char(s, '{');
        for (const char *q = path; *q != 0; ++q) {
            print_code(s, (uint8_t)*q);
        }
    }
    bool suppress = cell_get(s, CELL(REGION_INT, INT_PDFSUPPRESSWARNINGDUPMAP)) > 0;
    StrBuf kept = {0};
    const char *start = (const char *)text;
    const char *end = start + length;
    for (const char *q = start; q < end;) {
        const char *eol = memchr(q, '\n', (size_t)(end - q));
        if (eol == NULL) {
            eol = end;
        }
        size_t n = map_tfm_length(q, eol);
        if (n > 0) {
            bool present = map_has_entry(s, p, q, n);
            bool take = true;
            if (mode == 0 && present) {
                take = false;
                if (!suppress) {
                    map_warn(s, path, "fontmap entry for `", q, n, "' already exists, duplicates ignored");
                }
            }
            if (mode != 0 && present && map_in_use(s, q, n)) {
                take = false;
                map_warn(s, path, "fontmap entry for `", q, n, "' has been used, replace/delete not allowed");
            }
            if (take) {
                strbuf_append_bytes(&kept, (const uint8_t *)q, (size_t)(eol - q));
                strbuf_append_text(&kept, "\n");
                map_set_entry(s, q, n, mode != 1);
            }
        }
        q = eol + 1;
    }
    if (path != NULL) {
        print_char(s, '}');
    }
    pdf_item_text(item, kept.data, kept.length);
    strbuf_free(&kept);
}

/* `fetch_why` (of FETCH_WHY_MAX bytes) receives the reason when the file is in the tree and cannot be fetched (font_lookup ends the
 * job then). */
enum { FETCH_WHY_MAX = 1024 };
static void read_enc(TexState *s, struct PdfState *p, PdfFont *f, const char *name, char *fetch_why) {
    (void)s;
    char *path = NULL;
    TreeResult found = tree_get(&p->enc_tree, "fonts/enc", name, &path, fetch_why, FETCH_WHY_MAX);
    if (found == TREE_FAILED) { f->why = xstrdup("encoding file not fetched"); return; }
    if (!path) { f->why = xstrdup("encoding file not found"); return; }
    uint8_t *data;
    size_t length;
    if (!file_read_all(path, &data, &length)) { free(path); f->why = xstrdup("encoding file unreadable"); return; }
    f->enc_path = path;
    /* /Name [ /g0 /g1 ... ] def, with % comments */
    char *text = xmalloc(length + 1);
    memcpy(text, data, length);
    text[length] = 0;
    free(data);
    for (char *q = text; *q != 0; ++q) {                                        /* the comments become spaces */
        if (*q != '%') {
            continue;
        }
        while (*q != 0 && *q != '\n') {
            *q = ' ';
            ++q;
        }
        if (*q == 0) {
            break;                                                         /* (a comment on the last line, with no newline after it) */
        }
    }
    char *open = strchr(text, '[');
    if (!open) { free(text); f->why = xstrdup("encoding file has no glyph array"); return; }
    int count = 0;
    for (char *q = open + 1; *q && *q != ']' && count < 256;) {
        while (*q == ' ' || *q == '\n' || *q == '\r' || *q == '\t') ++q;
        if (*q == '/') {
            char *b = q + 1;
            q = b;
            while (*q && *q != ' ' && *q != '\n' && *q != '\r' && *q != '\t' && *q != ']' && *q != '/') ++q;      /* (a name ends at the next slash: "/d/e") */
            char save = *q;
            *q = 0;
            f->enc_names[count++] = xstrdup(b);
            *q = save;
        } else if (*q && *q != ']') ++q;
    }
    free(text);
    f->has_enc = true;
    (void)s;
}

/* Finds out where the outline of a font is: pdftex.map names the file (and the encoding), the tree has the file,
 * and the outlines built into the binary cover Computer Modern when the tree does not. */
static PdfFont *font_lookup(TexState *s, const char *tfm) {
    struct PdfState *p = s->pdf;
    for (size_t i = 0; i < p->nfonts; ++i) if (!strcmp(p->fonts[i].tfm, tfm)) return &p->fonts[i];
    tree_font_map(s, tfm);                              /* (before the entry is made: a failure ends the job) */
    p->fonts = xgrow(p->fonts, &p->fonts_cap, p->nfonts + 1, sizeof *p->fonts, 8);
    PdfFont *f = &p->fonts[p->nfonts++];
    memset(f, 0, sizeof *f);
    f->extend = 1.0;
    f->tfm = xstrdup(tfm);
    char line[1024], pfb_name[256] = "", enc_name[256] = "";
    char fetch_why[FETCH_WHY_MAX];
    fetch_why[0] = 0;
    map_read(s, p);
    f->psname = NULL;
    bool named_by_items = false;
    bool have_line = map_line_items(p, tfm, line, sizeof line, &named_by_items);
    /* (pdftex.map, unless the document named the font, or a \pdfmapfile or \pdfmapline without a prefix came before it was read) */
    if (!have_line && !named_by_items && cell_peek(s, CELL(REGION_PSEUDO, PS_MAP_LOADED)) != 2) {
        have_line = map_line(p, tfm, line, sizeof line);
    }
    if (have_line) {
        char *tok = strtok(line, " \t\r");
        tok = strtok(NULL, " \t\r");                    /* the PostScript name */
        if (tok && tok[0] != '<' && tok[0] != '"') { f->psname = xstrdup(tok); tok = strtok(NULL, " \t\r"); }
        bool carried_embed = false;                     /* a '<' that stood alone, for the next name */
        bool carried_whole = false;
        for (; tok; tok = strtok(NULL, " \t\r")) {
            if (tok[0] == '"') {
                /* "enc ReEncodeFont" only names the encoding that <enc.enc gives; SlantFont and ExtendFont change the outline */
                bool first = true, transforms = false;
                double last_number = 0;
                for (;;) {
                    size_t n = strlen(tok);
                    char word[64];
                    snprintf(word, sizeof word, "%s", tok + (tok[0] == '"' ? 1 : 0));
                    size_t wl = strlen(word);
                    if (wl && word[wl - 1] == '"') word[wl - 1] = 0;
                    if (!strcmp(word, "SlantFont")) f->slant = last_number;
                    else if (!strcmp(word, "ExtendFont")) f->extend = last_number;
                    else if (!strcmp(word, "UnicodeFont") || !strcmp(word, "PS_RENAME")) transforms = true;
                    else if (word[0] && (word[0] == '-' || word[0] == '.' || (word[0] >= '0' && word[0] <= '9'))) last_number = atof(word);
                    if (n && tok[n - 1] == '"' && !(first && n == 1)) break;          /* the token that closes the string */
                    first = false;
                    tok = strtok(NULL, " \t\r");
                    if (!tok) break;
                }
                if (transforms) { f->why = xstrdup("the map line has PostScript code (UnicodeFont ...)"); break; }
                continue;
            }
            /* pdfTeX's fm_scan_line: '<' and then one '<' or '[' may stand alone ("< prodint.pfb", "<< foo.pfb"); they then apply
             * to the next file name. "<<" and "<[" both mean the whole program, not a subset. */
            bool embed = false;
            bool whole = false;
            const char *name = tok;
            if (name[0] == '<') {
                embed = true;
                ++name;
                if (*name == '<' || *name == '[') {
                    whole = true;
                    ++name;
                }
            }
            if (name[0] == 0) {
                carried_embed = embed;
                carried_whole = whole;
                continue;
            }
            if (!embed && carried_embed) {
                embed = true;
                whole = carried_whole;
            }
            carried_embed = false;
            carried_whole = false;
            size_t n = strlen(name);
            if (!embed && n > 4 && !strcasecmp(name + n - 4, ".enc")) {
                snprintf(enc_name, sizeof enc_name, "%s", name);       /* (an encoding needs no '<') */
            }
            if (embed) {
                if (n > 4 && !strcasecmp(name + n - 4, ".enc")) {
                    snprintf(enc_name, sizeof enc_name, "%s", name);
                } else if (n > 4 && !strcasecmp(name + n - 4, ".pfb")) {
                    snprintf(pfb_name, sizeof pfb_name, "%s", name);
                    f->full = whole;
                } else if (n > 4 && !strcasecmp(name + n - 4, ".ttf")) {
                    f->why = xstrdup("TrueType outlines");
                } else if (n > 4 && !strcasecmp(name + n - 4, ".otf")) {
                    f->why = xstrdup("OpenType outlines");
                } else if (!f->why) {
                    snprintf(pfb_name, sizeof pfb_name, "%s.pfb", name);
                    f->full = whole;
                }
            }
        }
    }
    if (!f->why && pfb_name[0]) {
        char *path = NULL;
        TreeResult found = tree_get(&p->type1_tree, "fonts/type1", pfb_name, &path, fetch_why, sizeof fetch_why);
        if (found == TREE_FAILED) {
            f->why = xstrdup("outline file not fetched");
        }
        if (path) {
            if (!file_read_all(path, &f->program, &f->program_len)) f->program = NULL;
            f->pfb_path = path;
        }
    }
    if (!f->why && !f->program) f->why = xstrdup(pfb_name[0] ? "its outline file is not in the TeX tree" : "no entry in pdftex.map");
    if (!f->why && pfb_name[0]) {
        f->pfb_name = xstrdup(pfb_name);
    }
    if (!f->why && enc_name[0]) {
        read_enc(s, p, f, enc_name, fetch_why);
        if (f->has_enc) {
            f->enc_name = xstrdup(enc_name);
        }
    }
    if (!f->why) {
        const char *pf = (const char *)f->program;
        size_t n = f->program_len;
        size_t skip_header = 0;                                   /* the 6-byte header of the first segment holds NUL bytes: the text starts after it */
        if (n >= 6 && (uint8_t)pf[0] == 0x80) {
            skip_header = 6;
        }
        const char *whole = pf;
        size_t whole_length = n;
        pf += skip_header;
        n -= skip_header;
        /* /FontName, /FontBBox and /ItalicAngle from the clear-text part */
        char *head = xmalloc(n < 8192 ? n + 1 : 8193);
        memcpy(head, pf, n < 8192 ? n : 8192);
        head[n < 8192 ? n : 8192] = 0;
        if (!f->psname) {
            const char *fn = strstr(head, "/FontName /");
            if (fn) {
                fn += 11;
                size_t k = 0;
                while (fn[k] && fn[k] != ' ' && fn[k] != '\n' && fn[k] != '\r' && k < 120) ++k;
                f->psname = xmalloc(k + 1);
                memcpy(f->psname, fn, k);
                f->psname[k] = 0;
            }
        }
        const char *bb = strstr(head, "/FontBBox");
        if (bb) {
            bb += 9;
            while (*bb && *bb != '{' && *bb != '[') ++bb;
            if (*bb) sscanf(bb + 1, "%d %d %d %d", &f->bbox[0], &f->bbox[1], &f->bbox[2], &f->bbox[3]);
        }
        const char *ia = strstr(head, "/ItalicAngle");
        if (ia) f->angle = atof(ia + 12);
        if (f->slant != 0) {
            f->angle -= atan(f->slant) * 180.0 / 3.14159265358979323846;       /* a slanted font leans further */
        }
        free(head);
        if (!f->psname) f->psname = xstrdup(tfm);
        if (f->slant != 0 || f->extend != 1.0) {                  /* pdfTeX names a transformed font so that it differs from the original */
            char suffix[64] = "";
            if (f->slant != 0) snprintf(suffix + strlen(suffix), sizeof suffix - strlen(suffix), "-Slant_%d", (int)(f->slant * 1000 + (f->slant < 0 ? -0.5 : 0.5)));
            if (f->extend != 1.0) snprintf(suffix + strlen(suffix), sizeof suffix - strlen(suffix), "-Extend_%d", (int)(f->extend * 1000 + 0.5));
            char *np = xmalloc(strlen(f->psname) + strlen(suffix) + 1);
            sprintf(np, "%s%s", f->psname, suffix);
            free(f->psname);
            f->psname = np;
        }
        /* the program must be a .pfb: segments 0x80 1/2/3 */
        if (whole_length < 6 || (uint8_t)whole[0] != 0x80) {
            char message[T1_ERROR_MAX];
            snprintf(message, sizeof message, "font file %s: not in .pfb format", pfb_name);
            f->why = xstrdup(message);
        }
    }
    if (!f->why && (!f->full || !f->has_enc)) {
        /* the glyph each character code means in the program's own encoding; also the first check that the file can be read */
        char error[T1_ERROR_MAX];
        if (!t1_builtin_encoding(f->program, f->program_len, f->pfb_name, f->builtin_names, error, sizeof error)) {
            f->why = xstrdup(error);
        }
    }
    f->ok = f->why == NULL;
    if (fetch_why[0] != 0) {
        /* a file of the tree that cannot be fetched: the entry goes (the next build looks again), and the job ends */
        free(f->tfm); free(f->psname); free(f->program); free(f->why); free(f->enc_name); free(f->enc_path); free(f->pfb_name); free(f->pfb_path);
        for (int k = 0; k < 256; ++k) {
            free(f->enc_names[k]);
            free(f->builtin_names[k]);
        }
        p->nfonts -= 1;
        tex_fetch_failed(s, fetch_why);
    }
    return f;
}

/* ---- the map entry of a figure's font, by its PostScript name (pdfTeX's lookup_fontmap, for copyFont) ----
 * pdfTeX keeps a second tree of the map entries, by PostScript name, SlantFont and ExtendFont, of those that embed a Type 1 font
 * file (ps_tree): pdftex.map adds its lines to it the first time a name comes (later ones are ignored), a \pdfmapfile or
 * \pdfmapline adds (+), replaces (=) or removes (-) the entry of its name. A figure's font is replaced when the entry of its name
 * has a font file the tree holds. */
typedef struct {
    char tfm[256];
    char ps[256];
    bool has_ps;
    long slant;                     /* SlantFont and ExtendFont times 1000, rounded, 0 when not given (pdfTeX's fm_entry) */
    long extend;
    bool type1_file;                /* a font file with '<' that is not TrueType or OpenType */
    char file[256];                 /* its name, ".pfb" added when it has no extension (as font_lookup) */
} MapPsEntry;

static long map_thousandths(double value) {
    double scaled = value * 1000.0;
    if (scaled < 0) {
        return (long)(scaled - 0.5);
    }
    return (long)(scaled + 0.5);
}

/* The fields of a map line that the tree of PostScript names needs. False for a comment or an empty line. */
static bool map_ps_entry(const char *line, size_t length, MapPsEntry *out) {
    memset(out, 0, sizeof *out);
    char copy[1024];
    if (length >= sizeof copy) {
        length = sizeof copy - 1;
    }
    memcpy(copy, line, length);
    copy[length] = 0;
    if (map_tfm_length(copy, copy + length) == 0) {
        return false;
    }
    char *save = NULL;
    char *tok = strtok_r(copy, " \t\r", &save);
    if (tok == NULL) {
        return false;
    }
    snprintf(out->tfm, sizeof out->tfm, "%s", tok);
    tok = strtok_r(NULL, " \t\r", &save);
    if (tok != NULL && tok[0] != '<' && tok[0] != '"') {
        snprintf(out->ps, sizeof out->ps, "%s", tok);
        out->has_ps = true;
        tok = strtok_r(NULL, " \t\r", &save);
    }
    bool carried_embed = false;
    for (; tok != NULL; tok = strtok_r(NULL, " \t\r", &save)) {
        if (tok[0] == '"') {
            double last_number = 0;
            bool first = true;
            for (;;) {
                size_t n = strlen(tok);
                char word[64];
                if (tok[0] == '"') {
                    snprintf(word, sizeof word, "%s", tok + 1);
                } else {
                    snprintf(word, sizeof word, "%s", tok);
                }
                size_t wl = strlen(word);
                if (wl > 0 && word[wl - 1] == '"') {
                    word[wl - 1] = 0;
                }
                if (strcmp(word, "SlantFont") == 0) {
                    out->slant = map_thousandths(last_number);
                } else if (strcmp(word, "ExtendFont") == 0) {
                    out->extend = map_thousandths(last_number);
                } else if (word[0] == '-' || word[0] == '.' || (word[0] >= '0' && word[0] <= '9')) {
                    last_number = atof(word);
                }
                if (n > 0 && tok[n - 1] == '"' && !(first && n == 1)) {
                    break;
                }
                first = false;
                tok = strtok_r(NULL, " \t\r", &save);
                if (tok == NULL) {
                    break;
                }
            }
            if (tok == NULL) {
                break;
            }
            continue;
        }
        bool embed = false;
        const char *name = tok;
        if (name[0] == '<') {
            embed = true;
            name += 1;
            if (name[0] == '<' || name[0] == '[') {
                name += 1;
            }
        }
        if (name[0] == 0) {
            carried_embed = embed;
            continue;
        }
        if (!embed && carried_embed) {
            embed = true;
        }
        carried_embed = false;
        if (!embed) {
            continue;
        }
        size_t n = strlen(name);
        if (n > 4 && strcasecmp(name + n - 4, ".enc") == 0) {
            continue;
        }
        if (n > 4 && (strcasecmp(name + n - 4, ".ttf") == 0 || strcasecmp(name + n - 4, ".otf") == 0 || strcasecmp(name + n - 4, ".ttc") == 0)) {
            out->type1_file = false;
            out->file[0] = 0;
            continue;
        }
        out->type1_file = true;
        if (n > 4 && strcasecmp(name + n - 4, ".pfb") == 0) {
            snprintf(out->file, sizeof out->file, "%s", name);
        } else {
            snprintf(out->file, sizeof out->file, "%s.pfb", name);
        }
    }
    return true;
}

static bool map_ps_matches(const MapPsEntry *e, const char *ps, long slant, long extend) {
    return e->has_ps && strcmp(e->ps, ps) == 0 && e->slant == slant && e->extend == extend;
}

/* The entry of pdftex.map for the key: the first line that names it with a Type 1 font file. */
static bool map_ps_scan(struct PdfState *p, const char *ps, long slant, long extend, MapPsEntry *out) {
    if (p->map_text == NULL) {
        return false;
    }
    const char *text = p->map_text;
    size_t length = p->map_len;
    size_t n = strlen(ps);
    if (n == 0) {
        return false;
    }
    for (size_t at = 0; at + n <= length; ++at) {
        if (text[at] != ps[0] || memcmp(text + at, ps, n) != 0) {
            continue;
        }
        if (at == 0 || (text[at - 1] != ' ' && text[at - 1] != '\t')) {
            continue;
        }
        size_t after = at + n;
        if (after < length && text[after] != ' ' && text[after] != '\t' && text[after] != '\r' && text[after] != '\n') {
            continue;
        }
        size_t start = at;
        while (start > 0 && text[start - 1] != '\n') {
            start -= 1;
        }
        size_t end = after;
        while (end < length && text[end] != '\n') {
            end += 1;
        }
        MapPsEntry entry;
        if (map_ps_entry(text + start, end - start, &entry) && map_ps_matches(&entry, ps, slant, extend) && entry.type1_file) {
            *out = entry;
            return true;
        }
        at = end;
    }
    return false;
}

/* Figures ask for the same PostScript names on every build. Keep a bounded ring
 * of hits and misses for the immutable default map only. map_read drops it when
 * replacing the text; document map changes and file availability are checked below. */
enum { MAP_PS_SLOTS = 32 };
struct MapPsCache {
    MapPsEntry entries[MAP_PS_SLOTS];
    size_t count, next;
};

static bool map_ps_default(struct PdfState *p, const char *ps, long slant, long extend, MapPsEntry *out) {
    if (p->map_text == NULL) {
        return false;
    }
    if (p->map_ps_cache == NULL) {
        p->map_ps_cache = xcalloc(1, sizeof *p->map_ps_cache);
    }
    struct MapPsCache *cache = p->map_ps_cache;
    for (size_t i = 0; i < cache->count; ++i) {
        const MapPsEntry *entry = &cache->entries[i];
        if (map_ps_matches(entry, ps, slant, extend)) {
            if (entry->type1_file) {
                *out = *entry;
            }
            return entry->type1_file;
        }
    }
    MapPsEntry *entry = &cache->entries[cache->next];
    if (map_ps_scan(p, ps, slant, extend, entry)) {
        *out = *entry;
    } else {
        /* A miss keeps just the lookup key. ps is a suffix of name[256] in figure_font_map. */
        memset(entry, 0, sizeof *entry);
        memcpy(entry->ps, ps, strlen(ps) + 1);
        entry->has_ps = true;
        entry->slant = slant;
        entry->extend = extend;
    }
    cache->next = (cache->next + 1) % MAP_PS_SLOTS;
    if (cache->count < MAP_PS_SLOTS) {
        cache->count += 1;
    }
    return entry->type1_file;
}

/* The PdfFont that replaces a figure's font of this /BaseFont, as an index into p->fonts, or SIZE_MAX when pdfTeX copies the font. */
static size_t figure_font_map(TexState *s, struct PdfState *p, const char *base_font) {
    char name[256];
    if (strlen(base_font) >= sizeof name) {
        return SIZE_MAX;
    }
    snprintf(name, sizeof name, "%s", base_font);
    /* the subset tag, then -Slant_<n> and -Extend_<n> at the end of the name */
    char *ps = name;
    if (strlen(name) > 7) {
        int i = 0;
        while (i < 6 && name[i] >= 'A' && name[i] <= 'Z') {
            i += 1;
        }
        if (i == 6 && name[6] == '+') {
            ps = name + 7;
        }
    }
    long slant = 0;
    long extend = 0;
    char *slant_at = strstr(ps, "-Slant_");
    if (slant_at != NULL) {
        char *digits = slant_at + 7;
        char *end = NULL;
        long value = strtol(digits, &end, 10);
        if (end != digits && *end == 0) {
            slant = value;
            *slant_at = 0;
        } else if (end != digits) {
            char *extend_at = strstr(end, "-Extend_");
            if (extend_at != NULL) {
                char *extend_digits = extend_at + 8;
                char *extend_end = NULL;
                long extend_value = strtol(extend_digits, &extend_end, 10);
                if (extend_end != extend_digits && *extend_end == 0) {
                    slant = value;
                    extend = extend_value;
                    *slant_at = 0;
                }
            }
        }
    } else {
        char *extend_at = strstr(ps, "-Extend_");
        if (extend_at != NULL) {
            char *digits = extend_at + 8;
            char *end = NULL;
            long value = strtol(digits, &end, 10);
            if (end != digits && *end == 0) {
                extend = value;
                *extend_at = 0;
            }
        }
    }
    map_read(s, p);
    MapPsEntry found;
    bool have = false;
    if (cell_peek(s, CELL(REGION_PSEUDO, PS_MAP_LOADED)) != 2) {
        have = map_ps_default(p, ps, slant, extend, &found);
    }
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_MAP) {
            continue;
        }
        const char *text = (const char *)it->text;
        const char *end = text + it->ntext;
        for (const char *q = text; q < end;) {
            const char *eol = memchr(q, '\n', (size_t)(end - q));
            if (eol == NULL) {
                eol = end;
            }
            MapPsEntry entry;
            if (map_ps_entry(q, (size_t)(eol - q), &entry) && map_ps_matches(&entry, ps, slant, extend)) {
                switch (it->flags) {
                case 0:
                    if (!have && entry.type1_file) {
                        found = entry;
                        have = true;
                    }
                    break;
                case 1:
                    have = false;
                    break;
                case 2:
                    have = entry.type1_file;
                    if (have) {
                        found = entry;
                    }
                    break;
                default:
                    tex_fatal(s, "This can't happen (map item mode %u)", (unsigned)it->flags);
                }
            }
            q = eol + 1;
        }
    }
    if (!have) {
        return SIZE_MAX;
    }
    /* fm_valid_for_font_replacement: the font file is in the tree */
    char *path = NULL;
    char why[FETCH_WHY_MAX];
    why[0] = 0;
    TreeResult exists = tree_get(&p->type1_tree, "fonts/type1", found.file, &path, why, sizeof why);
    free(path);
    if (exists == TREE_FAILED) {
        tex_fetch_failed(s, why);
        return SIZE_MAX;
    }
    if (exists != TREE_FOUND) {
        return SIZE_MAX;
    }
    PdfFont *pf = font_lookup(s, found.tfm);
    char expected[400];
    snprintf(expected, sizeof expected, "%s", ps);
    if (slant != 0) {
        snprintf(expected + strlen(expected), sizeof expected - strlen(expected), "-Slant_%ld", slant);
    }
    if (extend != 0) {
        snprintf(expected + strlen(expected), sizeof expected - strlen(expected), "-Extend_%ld", extend);
    }
    /* (the TFM name of the entry is looked up as a TeX font of that name would be: a later line for it that names another program
     * leaves the figure's font as it is) */
    if (!pf->ok || pf->psname == NULL || strcmp(pf->psname, expected) != 0) {
        return SIZE_MAX;
    }
    return (size_t)(pf - p->fonts);
}

/* pdfTeX names the map file in the log when it first writes a page: "{path}". */
void pdf_announce_map(TexState *s) {
    if (!s->pdf) s->pdf = xcalloc(1, sizeof *s->pdf);
    map_read(s, s->pdf);
    print_char(s, '{');
    for (const char *q = s->pdf->map_path ? s->pdf->map_path : "pdftex.map"; *q; ++q) print_code(s, (uint8_t)*q);
    print_char(s, '}');
}

static int64_t pdf_written_size(const Font *font, int64_t *z_sp);

/* kpathsea's kpse_magstep_fix: the resolution of the magstep of `base` within one of `dpi`, or dpi when there is none. A magstep is
 * base times 1.2 to the power n/2 (half steps 1.095445115, eight half steps 2.0736), rounded; the search stops at the first magstep
 * past dpi or after 40 steps. */
static long magstep_resolution(int n, long base) {
    bool negative = false;
    if (n < 0) {
        negative = true;
        n = -n;
    }
    double t = 1.0;
    if (n & 1) {
        n &= ~1;
        t = 1.095445115;
    }
    while (n > 8) {
        n -= 8;
        t = t * 2.0736;
    }
    while (n > 0) {
        n -= 2;
        t = t * 1.2;
    }
    if (negative) {
        return (long)((double)base / t + .5);
    }
    return (long)((double)base * t + .5);
}

static long magstep_fix(long dpi, long base) {
    enum { MAGSTEP_MAX = 40 };
    int sign = 1;
    if (dpi < base) {
        sign = -1;
    }
    long real_dpi = 0;
    for (int m = 0; real_dpi == 0 && m < MAGSTEP_MAX; ++m) {
        long mdpi = magstep_resolution(m * sign, base);
        long gap = mdpi - dpi;
        if (gap < 0) {
            gap = -gap;
        }
        if (gap <= 1) {
            real_dpi = mdpi;
        } else if ((mdpi - dpi) * sign > 0) {
            real_dpi = dpi;
        }
    }
    if (real_dpi == 0) {
        return dpi;
    }
    return real_dpi;
}

/* The resolution pdfTeX asks kpathsea for a PK font of font f at (writet3.c, writepk): the fixed resolution scaled by the font's size
 * over its design size, worked out in single precision as pdfTeX's C code does, with pdfTeX's size of the font (the size in bp to four
 * decimals, back in sp: pdf_use_font), rounded, then moved onto a magstep within one. The fixed resolution is \pdfpkresolution as the
 * first box was shipped (PS_PKRES), or as it is now before that. */
long pdf_pk_dpi(TexState *s, long font) {
    long res = (long)cell_get(s, CELL(REGION_PSEUDO, PS_PKRES));
    if (res == 0) {
        res = pdf_fixed_pk_resolution(s);
    }
    const Font *tf = font_of(s, font);
    int64_t size_sp = 0;
    pdf_written_size(tf, &size_sp);
    float ratio = (float)size_sp / (float)tf->dsize;
    float scaled = ratio * (float)res;
    double wanted = (double)scaled;
    long rounded = 0;
    if (wanted >= 0.0) {
        rounded = (long)(wanted + 0.5);
    } else {
        rounded = (long)(wanted - 0.5);
    }
    return magstep_fix(rounded, res);
}

/* The PK file of font `font` (a root) at `dpi`, found in the tree or made by METAFONT (pdfpk.h); NULL data and length may be passed
 * when only whether there is one matters. */
bool pdf_font_pk(TexState *s, long font, long dpi, const uint8_t **data, size_t *length) {
    if (!s->pdf) {
        s->pdf = xcalloc(1, sizeof *s->pdf);
    }
    long res = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_PKRES));
    if (res == 0) {
        res = pdf_fixed_pk_resolution(s);
    }
    const uint8_t *bytes = NULL;
    size_t count = 0;
    bool ok = pk_table_get(s, &s->pdf->pk_table, &s->pdf->pk_tree, font_of(s, font)->name, res, dpi, &bytes, &count);
    if (data != NULL) {
        *data = bytes;
    }
    if (length != NULL) {
        *length = count;
    }
    return ok;
}

/* The fixed PK resolution as the writer sees it (no read noted): \pdfpkresolution fixed at the first shipped box. */
static long pk_resolution_peek(const TexState *s) {
    long res = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_PKRES));
    if (res == 0) {
        res = (long)cell_peek(s, CELL(REGION_INT, INT_PDFPKRESOLUTION));
        if (res < 72) {
            res = 72;
        }
        if (res > 8000) {
            res = 8000;
        }
    }
    return res;
}

/* \pdfpkresolution as pdfTeX fixes it when the first box is shipped: 72 at least, 8000 at most (fix_int). */
long pdf_fixed_pk_resolution(TexState *s) {
    long res = (long)cell_get(s, CELL(REGION_INT, INT_PDFPKRESOLUTION));
    if (res < 72) {
        return 72;
    }
    if (res > 8000) {
        return 8000;
    }
    return res;
}

/* The first character of font f that a shipped page or form puts (in the order of the page): pdfTeX makes the font's object then
 * (pdf_init_font). For a new object of a font with an outline that its map line re-encodes, it reads the encoding file to see whether
 * code 32 is a space (hasspacechar), and the log names the file, "{path}", the first time the file is read. A font without an outline
 * is a bitmap font: its PK file is found in the tree or made by METAFONT (pdf_font_pk), and one that cannot be had is a font that
 * pdfTeX does not find at the end of the job: it writes the fonts newest first (pdf_create_obj puts a font at the head of its list),
 * so the font its error names is the one whose first use came last. An expanded, copied or letterspaced font is the font it was made
 * from: pdfTeX gives it that font's object, and the encoding was read for that one. A font with an outline shares the object of the
 * first one used with the same TFM name (cmr10 at two sizes); any other font takes an object number of its own (pdfext.c, "object
 * numbers"). */
static bool font_shares_object(TexState *s, long font, long used_before) {
    const char *name = font_of(s, font)->name;
    long next = used_before;
    while (next != 0) {
        long other = next - 1;
        if (other < 0 || (size_t)other >= s->nfonts) {
            tex_fatal(s, "This can't happen (font chain)");
        }
        next = (long)cell_get(s, FONTEXP_CELL(other, FX_PDF_USED)) - 1;
        if (strcmp(font_of(s, other)->name, name) != 0) {
            continue;
        }
        PdfFont *g = font_lookup(s, font_of(s, other)->name);
        if (g->ok) {
            return true;
        }
    }
    return false;
}

void pdf_font_first_use(TexState *s, long font) {
    if (!s->pdf) {
        s->pdf = xcalloc(1, sizeof *s->pdf);
    }
    font = font_root(s, font);
    if (font_of(s, font)->ot != NULL) {
        return;                                     /* a native font: no map file, no encoding (pdfotf.c) */
    }
    if (cell_get(s, FONTEXP_CELL(font, FX_PDF_USED)) != 0) {
        return;
    }
    long used_before = (long)cell_get(s, CELL(REGION_PSEUDO, PS_PDF_USED_TOP));
    cell_set(s, FONTEXP_CELL(font, FX_PDF_USED), used_before + 1, true);
    cell_set(s, CELL(REGION_PSEUDO, PS_PDF_USED_TOP), font + 1, true);
    const Font *tf = font_of(s, font);
    bool outline = font_lookup(s, tf->name)->ok;
    if (!outline || !font_shares_object(s, font, used_before)) {
        pdf_objects_add(s, 1, 0);
    }
    PdfFont *f = font_lookup(s, tf->name);          /* (looked up again: font_shares_object may have moved the entries) */
    if (!f->ok) {
        if (!strcmp(f->why, "no entry in pdftex.map") && cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) > 0) {
            long dpi = pdf_pk_dpi(s, font);
            if (pdf_font_pk(s, font, dpi, NULL, NULL)) {
                cell_set(s, FONTEXP_CELL(font, FX_PDF_PK), dpi, true);
            } else {
                cell_set(s, CELL(REGION_PSEUDO, PS_BADFONT), font + 1, true);
            }
        }
        return;
    }
    if (!f->has_enc) {
        return;
    }
    /* (one of the fonts used before with the same encoding file had it read; font_lookup may move the entries, so the name and the
     * path are copies). The fonts used before are walked along their chain (FX_PDF_USED), newest first: the font table may hold fonts
     * of builds before, and the cells read must not depend on them; and the fonts a virtual font uses are not among those \font
     * loaded (PS_FONT_PTR). */
    char *enc_name = xstrdup(f->enc_name);
    char *enc_path = xstrdup(f->enc_path);
    bool read_before = false;
    long next = used_before;
    while (next != 0 && !read_before) {
        long other = next - 1;
        if (other < 0 || (size_t)other >= s->nfonts) {
            tex_fatal(s, "This can't happen (font chain)");
        }
        next = (long)cell_get(s, FONTEXP_CELL(other, FX_PDF_USED)) - 1;
        PdfFont *g = font_lookup(s, font_of(s, other)->name);
        if (g->ok && g->has_enc && !strcmp(g->enc_name, enc_name)) {
            read_before = true;
        }
    }
    if (!read_before) {
        print_char(s, '{');
        for (const char *q = enc_path; *q; ++q) {
            print_code(s, (uint8_t)*q);
        }
        print_char(s, '}');
    }
    free(enc_name);
    free(enc_path);
}

void pdf_font_check(TexState *s, long font) {
    if (!s->pdf) s->pdf = xcalloc(1, sizeof *s->pdf);
    font = font_root(s, font);                 /* an expanded, copied or letterspaced font is written as the font it was made from */
    const Font *tf = font_of(s, font);
    if (tf->ot != NULL) {
        return;                                     /* a native font (pdfotf.c) */
    }
    PdfFont *f = font_lookup(s, tf->name);
    if (!f->ok && !strcmp(f->why, "no entry in pdftex.map") && cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) > 0) {
        /* pdfTeX writes a bitmap (PK) font at the resolution of pdf_pk_dpi, a Type 3 font (pdf_font_first_use found its PK file or
         * made it). One that cannot be had pdfTeX finds out about when it writes the fonts at the end of the job: the document
         * goes on and the error ends it (pdf_font_first_use says which font it names). With \pdfpkmode pdfTeX asks kpathsea for
         * that mode's PK files and mktexpk makes them in it: not done here (DEVIATIONS.md). */
        if (cell_get(s, CELL(REGION_TOKS, TOKS_PDFPKMODE)) != 0) {
            tex_unsupported(s, "\\pdfpkmode with the bitmap font %s", tf->name);
        }
        return;
    }
    if (!f->ok) tex_unsupported(s, "PDF output for font %s: %s", tf->name, f->why);
}

/* ---- the file ---- */

/* (one copy of the whole text: the dictionaries of a file are mostly fixed text, and appending it a byte at a time was a tenth of
 * assembling a file whose pages had not changed) */
static void put(StrBuf *b, const char *text) {
    strbuf_append_bytes(b, (const uint8_t *)text, strlen(text));
}
static void put_text_bytes(StrBuf *b, const char *text, int n) {
    if (n <= 0) {
        return;
    }
    strbuf_append_bytes(b, (const uint8_t *)text, (size_t)n);
}

/* An unsigned number in decimal, at least `min_digits` wide with leading zeros (20 at most): what "%zu" and "%010zu" write. The
 * object headers, the references of every page dictionary and the lines of the cross-reference table are written on every build
 * of the file, a few per object, and vsnprintf was a third of the time of assembling a file whose pages had not changed. */
static void put_uint(StrBuf *b, size_t value, int min_digits) {
    char digits[20];
    int at = (int)sizeof digits;
    size_t rest = value;
    do {
        at -= 1;
        digits[at] = (char)('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    int wanted = min_digits;
    if (wanted > (int)sizeof digits) {
        wanted = (int)sizeof digits;
    }
    while ((int)sizeof digits - at < wanted) {
        at -= 1;
        digits[at] = '0';
    }
    put_text_bytes(b, digits + at, (int)sizeof digits - at);
}
/* "N 0 R", a reference (written for every page, destination, outline entry and name of a file: without vsnprintf) */
static void put_ref(StrBuf *b, size_t num) {
    put_uint(b, num, 1);
    strbuf_append_bytes(b, (const uint8_t *)" 0 R", 4);
}
/* pdfTeX's ext_xn_over_d: x * n / d in doubles, rounded half away from zero (a result above DBL_EPSILON up, any other down). */
static int64_t ext_xn_over_d(int64_t x, int64_t n, int64_t d) {
    double r = ((double)x * (double)n) / (double)d;
    if (r > DBL_EPSILON) {
        r += 0.5;
    } else {
        r -= 0.5;
    }
    return (int64_t)r;
}

/* pdfTeX's pdf_print_real(m, 6): m millionths, with the fraction's trailing zeros dropped. */
static void put_scale_millionths(StrBuf *b, int64_t m) {
    if (m < 0) {
        strbuf_append(b, '-');
        m = -m;
    }
    strbuf_printf(b, "%lld", (long long)(m / 1000000));
    int64_t fraction = m % 1000000;
    if (fraction == 0) {
        return;
    }
    int places = 6;
    while (fraction % 10 == 0) {
        fraction /= 10;
        places -= 1;
    }
    strbuf_printf(b, ".%0*lld", places, (long long)fraction);
}

/* \pdfdecimaldigits of the page being written: one per thread, since page_content runs on the writer's threads (run_parallel) */
static _Thread_local int num_digits = 3;

/* A number with up to \pdfdecimaldigits decimals and no trailing zeros, as "%.*f" would round it. The scaled value is rounded
 * here when it is small enough that the error of the multiplication (under 2^-21) cannot cross a half; a value near a half,
 * or a large one, goes through snprintf, which rounds the exact binary value. */
static void put_num(StrBuf *b, double v) {
    static const double scale_of_digits[7] = { 1.0, 10.0, 100.0, 1000.0, 10000.0, 100000.0, 1000000.0 };
    static const long long modulus_of_digits[7] = { 1, 10, 100, 1000, 10000, 100000, 1000000 };
    if (num_digits >= 0 && num_digits <= 6) {
        double scaled = v * scale_of_digits[num_digits];
        double magnitude = fabs(scaled);
        if (magnitude < 2147483648.0) {
            double whole = floor(magnitude);
            double fraction = magnitude - whole;
            if (fabs(fraction - 0.5) > 1e-6) {
                long long rounded = (long long)whole;
                if (fraction > 0.5) {
                    rounded += 1;
                }
                if (rounded == 0) {
                    put(b, "0");
                    return;
                }
                char digits[40];
                size_t at = sizeof digits;
                digits[--at] = 0;
                long long modulus = modulus_of_digits[num_digits];
                long long integer_part = rounded / modulus;
                long long fraction_part = rounded % modulus;
                int places = num_digits;
                while (places > 0 && fraction_part % 10 == 0) {
                    fraction_part /= 10;
                    places -= 1;
                }
                if (places > 0) {
                    for (int i = 0; i < places; ++i) {
                        digits[--at] = (char)('0' + fraction_part % 10);
                        fraction_part /= 10;
                    }
                    digits[--at] = '.';
                }
                do {
                    digits[--at] = (char)('0' + integer_part % 10);
                    integer_part /= 10;
                } while (integer_part > 0);
                if (scaled < 0) {
                    digits[--at] = '-';
                }
                strbuf_append_bytes(b, (const uint8_t *)digits + at, sizeof digits - 1 - at);
                return;
            }
        }
    }
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%.*f", num_digits, v);
    size_t n = strlen(tmp);
    while (n > 0 && tmp[n - 1] == '0') --n;
    if (n > 0 && tmp[n - 1] == '.') --n;
    tmp[n] = 0;
    if (!strcmp(tmp, "-0")) strcpy(tmp, "0");
    put(b, tmp);
}

#define BP_PER_SP (72.0 / 72.27 / 65536.0)

typedef struct { size_t offset; } XRef;

/* An insertion: a block of cached bytes that goes into the file at offset `at` of the small buffer `out` (the PDF is
 * assembled from pieces and written with writev, so cached objects are not copied). */
typedef struct { size_t at; const uint8_t *p; size_t n; uint8_t digest[16]; } Ins;

/* A place in the /ID's input while a file is assembled: the length of the small bytes and the number of blobs inserted so far. */
typedef struct {
    size_t out;
    size_t ins;
} IdMark;

typedef struct {
    StrBuf out;
    XRef *x;
    size_t nx, xcap, nmax;       /* nx: the last number given out in sequence; nmax: the highest number used */
    Ins *ins;
    size_t nins, icap, blob_total;
    PdfStats *st;               /* the statistics of the file being written (borrowed) */
    /* the /ID's leaves (see "the /ID"): where the first page begins and where what follows the last page begins, and the digest of
     * each page's leaf in file order */
    IdMark head_end, tail_start;
    uint8_t (*leaves)[16];
    size_t nleaves, leaves_cap;
    size_t id_page_bytes, id_page_hashed;
    /* buffers of the cache that blobs of this file point into and that the cache let go of while the file was assembled (a span
     * written again for a second page with the same entry): freed with the file */
    uint8_t **retired;
    size_t nretired, retired_cap;
} Pdf;

static size_t pdf_pos(const Pdf *w) { return w->out.length + w->blob_total; }

static IdMark id_mark(const Pdf *w) {
    IdMark m;
    m.out = w->out.length;
    m.ins = w->nins;
    return m;
}

/* A buffer of the cache that a blob of this file may point into is kept until the file has been written. */
static void pdf_retire(Pdf *w, uint8_t *buffer) {
    if (buffer == NULL) {
        return;
    }
    w->retired = xgrow(w->retired, &w->retired_cap, w->nretired + 1, sizeof *w->retired, 8);
    w->retired[w->nretired] = buffer;
    w->nretired += 1;
}

/* Makes room for the cross-reference entry of object number `num` (entries not written stay zero: free). */
static void pdf_xgrow(Pdf *w, size_t num) {
    if (num <= w->xcap) return;
    size_t cap = w->xcap ? w->xcap : 64;
    while (cap < num) cap *= 2;
    w->x = xrealloc(w->x, cap * sizeof *w->x);
    memset(w->x + w->xcap, 0, (cap - w->xcap) * sizeof *w->x);
    w->xcap = cap;
}

/* An object with a number chosen earlier (a reserved one, or one counted out in advance). */
static void pdf_begin_obj_num(Pdf *w, size_t num) {
    pdf_xgrow(w, num);
    w->x[num - 1].offset = pdf_pos(w);
    if (num > w->nmax) w->nmax = num;
    put_uint(&w->out, num, 1);
    put(&w->out, " 0 obj\n");
}

static size_t pdf_open_next_object(Pdf *w) {
    pdf_xgrow(w, w->nx + 1);
    if (w->nx + 1 > w->nmax) w->nmax = w->nx + 1;
    w->x[w->nx].offset = pdf_pos(w);
    ++w->nx;
    put_uint(&w->out, w->nx, 1);
    put(&w->out, " 0 obj\n");
    return w->nx;
}

static void pdf_blob(Pdf *w, const uint8_t *p, size_t n, const uint8_t *digest) {
    w->ins = xgrow(w->ins, &w->icap, w->nins + 1, sizeof *w->ins, 64);
    Ins *in = &w->ins[w->nins++];
    in->at = w->out.length; in->p = p; in->n = n;
    memcpy(in->digest, digest, 16);
    w->blob_total += n;
}

/* NUTEX_FAULT names a part of the PDF writer's reuse to break on purpose (as record.c's faults do for the recorder), so that a test
 * can show the comparison of warm and cold output notices it. Test aid only. */
static bool pdf_fault(const char *name) {
    const char *e = getenv("NUTEX_FAULT");
    if (e == NULL) {
        return false;
    }
    return strstr(e, name) != NULL;
}

/* Deflating a stream (zlib format, `level` above 0) is done in chunks of DEFLATE_CHUNK_BYTES of its data, each deflated on its own with
 * the 32 KB of data before it as its dictionary and ended with a sync flush (the last with the end of the stream), as pigz does: the
 * chunks of one large stream (a page of 100 KB, the one page a warm build usually deflates) run on several threads, and the bytes are
 * the same whoever deflates them. A stream of one chunk is deflated as compress2 would. */
enum { DEFLATE_CHUNK_BYTES = 32768, DEFLATE_WINDOW_BYTES = 32768 };

/* The deflated bytes of one chunk [start, end) of data[0, n) (a raw deflate stream, ended by a sync flush unless it is the last
 * chunk), or NULL when zlib fails. Touches nothing but its arguments: the workers of run_stream_jobs call it. */
static uint8_t *deflate_chunk(const uint8_t *data, size_t n, size_t start, size_t end, int level, size_t *packed_length) {
    z_stream z;
    memset(&z, 0, sizeof z);
    if (deflateInit2(&z, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return NULL;
    }
    if (start > 0) {
        size_t window = start;
        if (window > DEFLATE_WINDOW_BYTES) {
            window = DEFLATE_WINDOW_BYTES;
        }
        if (deflateSetDictionary(&z, data + start - window, (uInt)window) != Z_OK) {
            deflateEnd(&z);
            return NULL;
        }
    }
    bool last = end == n;
    size_t cap = (size_t)deflateBound(&z, (uLong)(end - start)) + 16;
    uint8_t *packed = xmalloc(cap);
    z.next_in = (Bytef *)(data + start);
    z.avail_in = (uInt)(end - start);
    z.next_out = packed;
    z.avail_out = (uInt)cap;
    int flush = Z_SYNC_FLUSH;
    if (last) {
        flush = Z_FINISH;
    }
    int status = deflate(&z, flush);
    bool done = false;
    if (last) {
        done = status == Z_STREAM_END;
    } else {
        done = status == Z_OK && z.avail_in == 0 && z.avail_out > 0;
    }
    if (!done) {
        deflateEnd(&z);
        free(packed);
        return NULL;
    }
    *packed_length = cap - z.avail_out;
    deflateEnd(&z);
    return packed;
}

static size_t deflate_chunk_count(size_t n) {
    if (n == 0) {
        return 1;
    }
    return (n + DEFLATE_CHUNK_BYTES - 1) / DEFLATE_CHUNK_BYTES;
}

/* The zlib stream of data[0, n) from its deflated chunks: the header compress2 writes at that level, the chunks, the Adler-32 of the
 * data. NULL when a chunk failed (the caller then writes the data as it is). */
static uint8_t *deflate_join(const uint8_t *data, size_t n, int level, uint8_t *const *chunks, const size_t *chunk_lengths, size_t nchunks,
                             size_t *packed_length) {
    size_t total = 6;
    for (size_t i = 0; i < nchunks; ++i) {
        if (chunks[i] == NULL) {
            return NULL;
        }
        total += chunk_lengths[i];
    }
    uint8_t *packed = xmalloc(total);
    /* CMF: deflate with a 32 KB window; FLG: the level class zlib writes (0: levels 0 and 1, 1: 2 to 5, 2: 6, 3: 7 to 9), and the
     * check bits that make the two bytes a multiple of 31 */
    unsigned level_class = 3;
    if (level < 2) {
        level_class = 0;
    } else if (level < 6) {
        level_class = 1;
    } else if (level == 6) {
        level_class = 2;
    }
    unsigned cmf = 0x78;
    unsigned flg = level_class << 6;
    flg += 31 - ((cmf << 8) + flg) % 31;
    packed[0] = (uint8_t)cmf;
    packed[1] = (uint8_t)flg;
    size_t at = 2;
    for (size_t i = 0; i < nchunks; ++i) {
        memcpy(packed + at, chunks[i], chunk_lengths[i]);
        at += chunk_lengths[i];
    }
    uLong check = adler32(0L, Z_NULL, 0);
    size_t done = 0;
    while (done < n) {
        size_t step = n - done;
        if (step > (size_t)1 << 30) {
            step = (size_t)1 << 30;
        }
        check = adler32(check, data + done, (uInt)step);
        done += step;
    }
    packed[at] = (uint8_t)(check >> 24);
    packed[at + 1] = (uint8_t)(check >> 16);
    packed[at + 2] = (uint8_t)(check >> 8);
    packed[at + 3] = (uint8_t)check;
    *packed_length = at + 4;
    return packed;
}

/* The body of a stream object (everything after "N 0 obj\n") from data deflated or not: dictionary, data, endobj. */
static void stream_write(StrBuf *b, const uint8_t *data, size_t n, bool deflated, const char *extra) {
    put(b, "<<\n");
    if (extra) put(b, extra);                                   /* (not through strbuf_printf: the dictionary entries can be long) */
    strbuf_printf(b, "/Length %zu\n%s>>\nstream\n", n, deflated ? "/Filter /FlateDecode\n" : "");
    strbuf_append_bytes(b, data, n);
    put(b, "\nendstream\nendobj\n");
}

/* A stream to be deflated and appended to `out`, after which the MD5 of the whole of `out` goes to `digest`; or (`keep`) only to be
 * deflated, the bytes left in `packed` for the caller. The jobs of a file are independent, and so are the chunks of each, so they run
 * on several threads: deflating at level 9 is most of the time of writing a file (21 of the 110 ms of a cold build of a 56-page
 * document went to its page streams), and a warm build often deflates one large page. The bytes are the same whatever the order. */
typedef struct {
    const uint8_t *data;
    uint8_t *data_owned;        /* the data when the job owns it (freed when the job is done), else NULL */
    size_t length;
    PdfStreamKind kind;
    int level;
    bool keep;                  /* deflate only: no object is written, and the deflated bytes (NULL when zlib failed) stay in packed */
    uint8_t *packed;
    size_t packed_length;
    char extra[160];            /* dictionary entries, or empty */
    StrBuf out;
    uint8_t digest[16];
    size_t nchunks;             /* (0 when the stream is not deflated) */
    uint8_t **chunks;
    size_t *chunk_lengths;
    double *chunk_ms;           /* the time each chunk took to deflate (each written by the thread that deflates it) */
    /* a page whose content stream the job makes (data is NULL until then), with what page_content needs; else NULL */
    const PdfItem *content_item;
    const struct ContentContext *content;
    bool joined;                /* its object is written (stream_task_join has run) */
} StreamJob;

/* What making the content stream of a page needs besides the page (stream_job_make). */
typedef struct ContentContext {
    TexState *s;
    const int *font_num;
} ContentContext;

static void page_content(TexState *s, const PdfItem *it, StrBuf *c, const bool *font_used, const int *font_num);

/* One chunk of one job, or (in the second round) one job. */
typedef struct {
    StreamJob *job;
    size_t chunk;
} StreamTask;

static void stream_task_deflate(StreamTask *task) {
    StreamJob *job = task->job;
    size_t start = task->chunk * DEFLATE_CHUNK_BYTES;
    size_t end = start + DEFLATE_CHUNK_BYTES;
    if (end > job->length) {
        end = job->length;
    }
    double t0 = now_ms();
    job->chunks[task->chunk] = deflate_chunk(job->data, job->length, start, end, job->level, &job->chunk_lengths[task->chunk]);
    job->chunk_ms[task->chunk] = now_ms() - t0;
}

static void stream_task_join(StreamTask *task) {
    StreamJob *job = task->job;
    const char *extra = NULL;
    if (job->extra[0]) {
        extra = job->extra;
    }
    uint8_t *packed = NULL;
    size_t packed_length = 0;
    if (job->nchunks > 0) {
        packed = deflate_join(job->data, job->length, job->level, job->chunks, job->chunk_lengths, job->nchunks, &packed_length);
        for (size_t i = 0; i < job->nchunks; ++i) {
            free(job->chunks[i]);
        }
        free(job->chunks);
        free(job->chunk_lengths);
        job->chunks = NULL;
        job->chunk_lengths = NULL;
    }
    if (job->keep) {
        /* (NUTEX_FAULT=deflatefail: zlib fails on a stream with "%deflatefail" in its first 64 bytes, for the tests of a failed
         * deflate) */
        bool fail = false;
        for (size_t at = 0; at + 12 <= job->length && at < 64 && !fail; ++at) {
            fail = memcmp(job->data + at, "%deflatefail", 12) == 0;
        }
        if (fail && pdf_fault("deflatefail")) {
            free(packed);
            packed = NULL;
            packed_length = 0;
        }
        job->packed = packed;
        job->packed_length = packed_length;
        return;
    }
    if (packed) {
        stream_write(&job->out, packed, packed_length, true, extra);
    } else {
        stream_write(&job->out, job->data, job->length, false, extra);
    }
    free(packed);
    free(job->data_owned);
    job->data_owned = NULL;
    job->data = NULL;
    tex_md5(job->out.data, job->out.length, job->digest);
}

/* Work that runs on several threads: fn(arg, i) for every i below count, each index taken by one thread (the next one free). The
 * calls must touch nothing that another call writes; what they write is placed by their index, so the result does not depend on
 * which thread made it or in what order. */
typedef void (*ParallelFn)(void *arg, size_t index);

typedef struct {
    ParallelFn fn;
    void *arg;
    size_t count;
    atomic_size_t next;
} ParallelWork;

static void *parallel_worker(void *arg) {
    ParallelWork *work = arg;
    for (;;) {
        size_t i = atomic_fetch_add(&work->next, 1);
        if (i >= work->count) {
            return NULL;
        }
        work->fn(work->arg, i);
    }
}

enum { PARALLEL_THREADS_MAX = 16 };

/* The threads run_parallel uses at most: PARALLEL_THREADS_MAX, or fewer on a machine with fewer processors online, or the number
 * NUTEX_WRITER_THREADS gives (1 to PARALLEL_THREADS_MAX; for the tests, which compare files made on one thread and on many). */
static size_t parallel_threads(void) {
    const char *asked = getenv("NUTEX_WRITER_THREADS");
    if (asked != NULL && *asked != 0) {
        char *end = NULL;
        long threads = strtol(asked, &end, 10);
        if (*end == 0 && threads >= 1 && threads <= PARALLEL_THREADS_MAX) {
            return (size_t)threads;
        }
        fprintf(stderr, "NuTeX: NUTEX_WRITER_THREADS must be a number from 1 to %d; %s is not used\n", PARALLEL_THREADS_MAX, asked);
    }
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1) {
        return 1;                               /* (not known: this thread alone, which gives the same result) */
    }
    if (online > PARALLEL_THREADS_MAX) {
        return PARALLEL_THREADS_MAX;
    }
    return (size_t)online;
}

/* The writer's threads. They are started at the first parallel work and wait for the next: starting 15 threads and joining them took
 * 0.17 ms, and a file runs several rounds of work (the items' facts, the content streams, the deflating and the joining). A round
 * hands them `work` and waits until each has left it. Before a fork (solo.c) they are stopped and joined, and the next parallel work
 * starts them again: a child of fork must find no other thread, which might hold a lock it needs.
 *
 * NUTEX_WRITER_CHURN=1 (a test aid, tests/test_freeze.py RepackStress): between rounds the threads allocate, write and free memory
 * and take stdio's lock without pause, instead of sleeping, so that whatever moment a fork comes they are inside malloc. */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;                /* a round begins, or the threads are told to stop */
    pthread_cond_t done;                /* the last thread has left the round */
    bool started;                       /* the threads were started, and not stopped since */
    bool stopping;                      /* the threads are told to end (pdf_threads_stop) */
    size_t nthreads;                    /* the threads that run */
    pthread_t threads[PARALLEL_THREADS_MAX];
    uint64_t round;                     /* the rounds begun */
    uint64_t start_round;               /* the rounds begun when the threads were started (each one's first round is the next) */
    ParallelWork *work;                 /* the work of the round */
    size_t busy;                        /* the threads that have not left the round yet */
} WorkerPool;

static WorkerPool pool = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

/* A pthread call on the pool's lock or conditions failed: the threads cannot be coordinated any more. */
static void pool_check(int err, const char *what) {
    if (err == 0) {
        return;
    }
    fprintf(stderr, "NuTeX: %s (the writer's threads): %s\n", what, strerror(err));
    abort();
}

static bool pool_churns(void) {
    static int churn = -1;
    if (churn < 0) {
        const char *e = getenv("NUTEX_WRITER_CHURN");
        churn = 0;
        if (e != NULL && strcmp(e, "1") == 0) {
            churn = 1;
        }
    }
    return churn == 1;
}

enum { CHURN_BLOCKS = 64, CHURN_MAX_BYTES = 64 * 1024 };

/* NUTEX_WRITER_CHURN: one pass of allocating, writing and freeing blocks of many sizes below CHURN_MAX_BYTES (those malloc keeps in
 * its own arenas and caches, behind its locks), and of taking stdio's lock. */
static void pool_churn(unsigned *seed) {
    unsigned char *blocks[CHURN_BLOCKS];
    for (size_t k = 0; k < CHURN_BLOCKS; ++k) {
        *seed = *seed * 1103515245u + 12345u;
        size_t bytes = 16 + (size_t)(*seed >> 8) % CHURN_MAX_BYTES;
        blocks[k] = xmalloc(bytes);
        blocks[k][0] = (unsigned char)k;
        blocks[k][bytes - 1] = (unsigned char)k;
    }
    for (size_t k = 0; k < CHURN_BLOCKS; ++k) {
        free(blocks[k]);
    }
    flockfile(stderr);
    funlockfile(stderr);
}

static void *pool_worker(void *arg) {
    (void)arg;
    unsigned seed = 1;
    pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
    uint64_t seen = pool.start_round;
    for (;;) {
        while (pool.round == seen && !pool.stopping) {
            if (pool_churns()) {
                pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
                pool_churn(&seed);
                pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
            } else {
                pool_check(pthread_cond_wait(&pool.wake, &pool.lock), "pthread_cond_wait");
            }
        }
        if (pool.stopping) {
            break;
        }
        seen = pool.round;
        ParallelWork *work = pool.work;
        pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
        parallel_worker(work);
        pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
        pool.busy -= 1;
        if (pool.busy == 0) {
            pool_check(pthread_cond_signal(&pool.done), "pthread_cond_signal");
        }
    }
    pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
    return NULL;
}

/* Starts the threads, at most parallel_threads() - 1 of them (this thread works too). A thread that cannot be started is not an
 * error: its share is left to the threads that run, this one at least, and the result is the same. */
static void pool_start(void) {
    pool.started = true;
    pool.start_round = pool.round;          /* (read by each thread as it starts: pthread_create orders it) */
    size_t wanted = parallel_threads() - 1;
    for (size_t k = 0; k < wanted; ++k) {
        int e = pthread_create(&pool.threads[pool.nthreads], NULL, pool_worker, NULL);
        if (e != 0) {
            break;
        }
        pool.nthreads += 1;
    }
}

void pdf_threads_stop(void) {
    if (!pool.started) {
        return;
    }
    pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
    pool.stopping = true;
    pool_check(pthread_cond_broadcast(&pool.wake), "pthread_cond_broadcast");
    pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
    for (size_t k = 0; k < pool.nthreads; ++k) {
        pool_check(pthread_join(pool.threads[k], NULL), "pthread_join");
    }
    pool.nthreads = 0;
    pool.stopping = false;
    pool.started = false;
}

/* Runs fn over 0..count-1 on the writer's threads and this one. */
static void run_parallel(size_t count, ParallelFn fn, void *arg) {
    ParallelWork work;
    work.fn = fn;
    work.arg = arg;
    work.count = count;
    atomic_init(&work.next, 0);
    if (!pool.started) {
        pool_start();
    }
    if (count <= 1 || pool.nthreads == 0) {
        parallel_worker(&work);
        return;
    }
    pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
    pool.work = &work;
    pool.busy = pool.nthreads;
    pool.round += 1;
    pool_check(pthread_cond_broadcast(&pool.wake), "pthread_cond_broadcast");
    pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
    parallel_worker(&work);
    pool_check(pthread_mutex_lock(&pool.lock), "pthread_mutex_lock");
    while (pool.busy > 0) {
        pool_check(pthread_cond_wait(&pool.done, &pool.lock), "pthread_cond_wait");
    }
    pool.work = NULL;
    pool_check(pthread_mutex_unlock(&pool.lock), "pthread_mutex_unlock");
}

static void stream_task_deflate_at(void *arg, size_t index) {
    StreamTask *tasks = arg;
    stream_task_deflate(&tasks[index]);
}

static void stream_task_join_at(void *arg, size_t index) {
    StreamTask *tasks = arg;
    stream_task_join(&tasks[index]);
}

/* The deflating of a job is laid out: the level kept to 9 at most, and room for the chunks (none when the stream is not deflated). */
static void stream_job_chunks(StreamJob *job) {
    if (job->level > 9) {
        job->level = 9;
    }
    job->nchunks = 0;
    if (job->level > 0) {
        job->nchunks = deflate_chunk_count(job->length);
        job->chunks = xcalloc(job->nchunks, sizeof *job->chunks);
        job->chunk_lengths = xcalloc(job->nchunks, sizeof *job->chunk_lengths);
        job->chunk_ms = xcalloc(job->nchunks, sizeof *job->chunk_ms);
    }
}

/* A job that makes a page's content stream: the stream is made, and when it is deflated in one chunk or not at all (most pages), the
 * job is done here, on the thread that made it; a longer stream's chunks are left to the next round, to be deflated on several
 * threads. */
static void stream_job_make(StreamJob *job) {
    StrBuf content = {0};
    if (job->content_item != NULL) {
        page_content(job->content->s, job->content_item, &content, NULL, job->content->font_num);
    }
    job->data = content.data;
    job->data_owned = content.data;             /* (the job frees it) */
    job->length = content.length;
    stream_job_chunks(job);
    if (job->nchunks > 1) {
        return;
    }
    StreamTask task;
    task.job = job;
    task.chunk = 0;
    if (job->nchunks == 1) {
        stream_task_deflate(&task);
    }
    stream_task_join(&task);
    job->joined = true;
}

/* The first round: a task of a job that makes its stream (chunk ~0) or a chunk of a stream that is there already. */
static void stream_task_first_at(void *arg, size_t index) {
    StreamTask *tasks = arg;
    StreamTask *task = &tasks[index];
    if (task->chunk == SIZE_MAX) {
        stream_job_make(task->job);
        return;
    }
    stream_task_deflate(task);
}

/* Runs the jobs on the writer's threads: the content streams of pages are made and every chunk of every stream deflated, then each
 * job's chunks are joined and its object written. The order of the bytes does not depend on the threads. The wall time counts as
 * compression in the statistics (it includes making the content streams of the pages); the time of each chunk counts for its job's
 * kind. */
static void run_stream_jobs(StreamJob *jobs, size_t count, PdfStats *st) {
    if (count == 0) {
        return;
    }
    double t0 = now_ms();
    size_t ntasks = 0;
    for (size_t j = 0; j < count; ++j) {
        StreamJob *job = &jobs[j];
        if (job->content_item != NULL) {
            ntasks += 1;
            continue;
        }
        stream_job_chunks(job);
        ntasks += job->nchunks;
    }
    size_t room = ntasks;
    if (room < count) {
        room = count;
    }
    StreamTask *tasks = xmalloc((room + 1) * sizeof *tasks);
    size_t at = 0;
    for (size_t j = 0; j < count; ++j) {
        if (jobs[j].content_item != NULL) {
            tasks[at].job = &jobs[j];
            tasks[at].chunk = SIZE_MAX;
            at += 1;
            continue;
        }
        for (size_t i = 0; i < jobs[j].nchunks; ++i) {
            tasks[at].job = &jobs[j];
            tasks[at].chunk = i;
            at += 1;
        }
    }
    run_parallel(at, stream_task_first_at, tasks);
    /* the chunks of the content streams that were too long to be deflated by the thread that made them */
    at = 0;
    for (size_t j = 0; j < count; ++j) {
        if (jobs[j].content_item == NULL || jobs[j].joined) {
            continue;
        }
        for (size_t i = 0; i < jobs[j].nchunks; ++i) {
            if (at == room) {
                room = room * 2;
                tasks = xrealloc(tasks, (room + 1) * sizeof *tasks);
            }
            tasks[at].job = &jobs[j];
            tasks[at].chunk = i;
            at += 1;
        }
    }
    run_parallel(at, stream_task_deflate_at, tasks);
    for (size_t j = 0; j < count; ++j) {
        StreamJob *job = &jobs[j];
        if (job->nchunks == 0) {
            continue;
        }
        PdfStreamStats *ks = &st->streams[job->kind];
        ks->deflated += 1;
        ks->bytes += job->length;
        for (size_t i = 0; i < job->nchunks; ++i) {
            ks->ms += job->chunk_ms[i];
        }
        free(job->chunk_ms);
        job->chunk_ms = NULL;
    }
    at = 0;
    for (size_t j = 0; j < count; ++j) {
        if (jobs[j].joined) {
            continue;
        }
        tasks[at].job = &jobs[j];
        tasks[at].chunk = 0;
        at += 1;
    }
    run_parallel(at, stream_task_join_at, tasks);
    free(tasks);
    st->ms_compress += now_ms() - t0;
}

/* ---- text in a content stream ----
 *
 * A line of text is one TJ array. The glyphs of a run are strings in it, and between them stand the movements that the TeX list
 * makes (kerns, glue, the difference between the width TeX has for a glyph and the width in /Widths) as numbers in thousandths of
 * the font size. The writer works as pdfTeX does, in whole sp: it keeps the origin of the text line (what the Td and Tm written so
 * far add up to) and a pen (where a viewer's text position is after the last glyph and the last number), both as the lengths in sp
 * that the numbers written stand for. Every number written is a length in sp divided by a unit and rounded (halves away from zero),
 * and the length it stands for is the length less the remainder of that division cut off to whole sp (scaled_quotient). So the
 * rounding left over by one number is never lost: the next movement, measured from the pen, carries it.
 *
 *   A Td says the movement from the origin to the glyph in bp with \pdfdecimaldigits decimals (unit 100 bp, 6578176 sp, with
 *   digits + 2 decimals); the origin and the pen move by what it stands for. The origin of a new text object is pdfTeX's origin
 *   after BT has moved it back to the corner of the page (origin_set), which is the corner only up to the few sp that the rounding
 *   of the "cm" written before (for literals, \pdfsetmatrix, \pdfsave and \pdfrestore) leaves over.
 *   The font size in Tf is written in bp with four decimals; what it stands for in sp is the size a viewer works with (z_sp).
 *   A glyph moves the pen by its width in /Widths: TeX's width over z_sp in tenths of a thousandth, rounded, which is the number
 *   in /Widths, and the pen moves by what that number stands for.
 *   The number before a glyph is the movement from the pen to the glyph over z_sp, in thousandths.
 *   In an expanded font (Tm with the scale s = 1 + ratio/1000) the text space is scaled: a movement is taken back to it (divided by
 *   s, rounded) before it is divided by z_sp, and what a number n stands for is n thousandths of z_sp (rounded) times s (rounded).
 *   A glyph's width in the unscaled space is TeX's width of the expanded glyph divided by s (rounded), as tenths of a thousandth
 *   of z_sp (rounded); the pen moves by that many tenths of z_sp (rounded) times s (rounded). A letterspaced glyph has the /Widths
 *   entry of the font it is shown in instead.
 *
 * A new text position (Td, or Tm when an expanded font is in use) is written where a number cannot do: before the first glyph, when
 * the glyph is a unit of the digits or more off the pen's baseline, when the horizontal scale of the text matrix is not the one the
 * glyph needs, or when the number would be 32768 or more. A change of font on the baseline is a Tf in the middle of the line. Roadmap
 * 5.40 and 5.73 have the evidence for each rule.
 *
 * Everything here is a function of the page item and of the fonts' metrics, so nothing is carried from one page to another: a
 * page's content stream is the same whether it is made in a cold build or again in a warm one. */

#define TJ_NUMBER_LIMIT 32768       /* a movement of this many thousandths or more starts a new text position */
#define TJ_SIZE_DECIMALS 4          /* the font size in Tf is written with four decimals whatever \pdfdecimaldigits is */
#define TJ_SCALE_DECIMALS 3         /* so is the horizontal scale of an expanded font in Tm */
#define TJ_WIDTH_DECIMALS 4         /* /Widths are in thousandths of the size with one decimal: 10^-4 of it */
#define TJ_NUMBER_DECIMALS 3        /* a number of a TJ array is in thousandths of the size */
#define ONE_HUNDRED_BP_SP 6578176   /* 100 bp in sp: a length in bp with d decimals is a length over this with d + 2 */
#define PDF_MAX_DIGITS 4            /* \pdfdecimaldigits above this count as this */
#define EXTEND_ONE_U 1000000        /* a native font's extend= of 1 (none), in millionths */

typedef struct {
    bool in_text;
    bool have_position;             /* a Td or a Tm has been written since BT */
    bool array_open;                /* "[" has been written and "]TJ" has not; the array then holds an open string */
    long font_root;                 /* the font of the last Tf since BT, or -1 */
    long font;                      /* the font of the last glyph since BT (an expanded instance itself), or -1 */
    int64_t size_q;                 /* its size as written, in 10^-4 bp */
    int matrix_ratio;               /* the expansion of the text matrix in thousandths: Tm scales horizontally by 1 + ratio / 1000 */
    int32_t matrix_extend_u;        /* the text matrix of a native font's extend= and slant= options, in millionths: Tm is */
    int32_t matrix_slant_u;         /* [extend 0 slant 1 x y] (EXTEND_ONE_U and 0 for every other font) */
    bool group_open;                /* the text object is inside the "q ... BT" of a native font's color= or embolden= option */
    uint32_t group_rgba;            /* (text_group_begin), whose colour (RRGGBBAA), whether it has one, and line width (in */
    bool group_colored;             /* millionths of a point, 0 when it is not emboldened) these are: its ET is followed by Q */
    int64_t group_embolden_u;
    int64_t line_x_sp;              /* the origin of the text line: what the Td and Tm written since BT stand for, from the page's */
    int64_t line_y_sp;              /* lower left corner */
    int64_t pen_x_sp;               /* where a viewer's pen is now, in sp of the page (in the unscaled space of the text matrix */
    int64_t pen_y_sp;               /* when it is expanded: see text_glyph) */
    int64_t origin_x_sp;            /* pdfTeX's origin (pdf_origin_h and pdf_origin_v, from the page's lower left corner): what */
    int64_t origin_y_sp;            /* the "1 0 0 1 x y cm" written so far add up to, see origin_set */
    int64_t ctm_x_sp;               /* the translation of the graphics state as a viewer has it: the origin, but for what a Q */
    int64_t ctm_y_sp;               /* took back (a \pdfrestore away from its \pdfsave leaves the origin elsewhere, as in pdfTeX) */
    const PdfPlaceSink *places;     /* (pdf_page_places) told where each glyph and rule is drawn, or NULL */
    size_t op_index;                /* the operation of the page being written, for `places` */
} TextState;

/* \pdfdecimaldigits as the page's numbers use it: 0 to PDF_MAX_DIGITS. */
static int page_digits(int digits) {
    if (digits < 0) {
        return 0;
    }
    if (digits > PDF_MAX_DIGITS) {
        return PDF_MAX_DIGITS;
    }
    return digits;
}

static const int64_t power_of_ten[] = { 1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000 };

/* length / unit in units of 10^-decimals, rounded with halves away from zero, as the number the file says. *stands_for_sp is the
 * length in sp that this number stands for: the length less the remainder of the rounded division, the remainder cut off towards
 * zero to whole sp. unit must be positive; decimals is at most 8. */
static int64_t scaled_quotient(int64_t length, int64_t unit, int decimals, int64_t *stands_for_sp) {
    bool negative = length < 0;
    int64_t magnitude = length;
    if (negative) {
        magnitude = -length;
    }
    int64_t quotient = magnitude / unit;
    int64_t remainder = magnitude % unit;
    for (int i = 0; i < decimals; ++i) {
        quotient = 10 * quotient + (10 * remainder) / unit;
        remainder = (10 * remainder) % unit;
    }
    if (2 * remainder >= unit) {
        quotient += 1;
        remainder -= unit;
    }
    int64_t back = magnitude - remainder / power_of_ten[decimals];
    if (negative) {
        *stands_for_sp = -back;
        return -quotient;
    }
    *stands_for_sp = back;
    return quotient;
}

/* value * num / den rounded to the nearest integer, halves away from zero; den positive. */
static int64_t round_scaled(int64_t value, int64_t num, int64_t den) {
    int64_t product = value * num;
    if (product >= 0) {
        return (product + den / 2) / den;
    }
    return -((-product + den / 2) / den);
}

static void put_int(StrBuf *b, long value) {
    char digits[24];
    int at = (int)sizeof digits;
    unsigned long rest;
    if (value < 0) {
        rest = (unsigned long)(-value);
    } else {
        rest = (unsigned long)value;
    }
    do {
        at -= 1;
        digits[at] = (char)('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    if (value < 0) {
        at -= 1;
        digits[at] = '-';
    }
    put_text_bytes(b, digits + at, (int)sizeof digits - at);
}

/* value / 10^decimals as a decimal number with no trailing zeros and no point when the fraction is 0: 99626 at 4 is 9.9626, 5000 at 4
 * is 0.5, -720 at 3 is -0.72, 0 is 0. */
static void put_decimal(StrBuf *b, int64_t value, int decimals) {
    int64_t magnitude = value;
    if (value < 0) {
        put(b, "-");
        magnitude = -value;
    }
    int64_t modulus = power_of_ten[decimals];
    put_int(b, (long)(magnitude / modulus));
    int64_t fraction = magnitude % modulus;
    if (fraction == 0) {
        return;
    }
    int places = decimals;
    while (fraction % 10 == 0) {
        fraction /= 10;
        places -= 1;
    }
    put(b, ".");
    char digits[12];
    for (int i = places - 1; i >= 0; --i) {
        digits[i] = (char)('0' + fraction % 10);
        fraction /= 10;
    }
    put_text_bytes(b, digits, places);
}

/* A length in sp written in bp with `digits` decimals; returns the length it stands for. */
static int64_t put_bp(StrBuf *b, int64_t length_sp, int digits) {
    int64_t stands_for_sp = 0;
    int64_t q = scaled_quotient(length_sp, ONE_HUNDRED_BP_SP, digits + 2, &stands_for_sp);
    put_decimal(b, q, digits);
    return stands_for_sp;
}

/* The font size as Tf writes it (10^-4 bp) and the size in sp that it stands for: the size a viewer works with. For 10pt (655360
 * sp) it is 9.9626 and 655358 sp. */
static int64_t pdf_written_size(const Font *font, int64_t *z_sp) {
    return scaled_quotient((int64_t)font->size, ONE_HUNDRED_BP_SP, TJ_SIZE_DECIMALS + 2, z_sp);
}

/* The width of a character in the /Widths of its font, in tenths of a thousandth of the font size, and (in *stands_for_sp, when
 * not NULL) the width in sp that this number stands for at the written size: how far a viewer's pen moves for the glyph. */
static long pdf_width_tenths_sp(const Font *font, int code, int64_t *stands_for_sp) {
    int64_t back = 0;
    long tenths = 0;
    const CharInfo *info = font_info_of(font, code);
    if (info != NULL && info->exists && font->size > 0) {
        int64_t z_sp = 0;
        pdf_written_size(font, &z_sp);
        if (z_sp > 0) {
            tenths = (long)scaled_quotient((int64_t)info->wd, z_sp, TJ_WIDTH_DECIMALS, &back);
        }
    }
    if (stands_for_sp != NULL) {
        *stands_for_sp = back;
    }
    return tenths;
}

static long pdf_width_tenths(const Font *font, int code) {
    return pdf_width_tenths_sp(font, code, NULL);
}

static void put_newline_if_needed(StrBuf *c) {
    if (c->length > 0 && c->data[c->length - 1] != '\n') {
        put(c, "\n");
    }
}

/* Ends the TJ array, if one is open. */
static void text_close_array(StrBuf *c, TextState *t) {
    if (!t->array_open) {
        return;
    }
    put(c, ")]TJ");
    t->array_open = false;
}

/* The least movement of the origin that pdfTeX writes (min_bp_val): one unit of the last decimal of \pdfdecimaldigits, in sp,
 * rounded. */
static int64_t min_bp_sp(int digits) {
    int64_t unit = power_of_ten[digits + 2];
    return (ONE_HUNDRED_BP_SP + unit / 2) / unit;
}

/* pdfTeX's pdf_set_origin: moves the origin to (x_sp, y_sp) with "1 0 0 1 dx dy cm", unless both movements are less than
 * min_bp_sp. The origin moves by what the numbers written stand for, so the rounding of one movement is kept in the origin and
 * every later position is written from there, as pdfTeX writes it: a literal, \pdfsetmatrix, \pdfsave and \pdfrestore move the
 * origin to where they stand and leave it there, a text object begins with the origin moved back to the corner of the page, and
 * rules, images and forms are written from the origin. */
static void origin_set(StrBuf *c, TextState *t, int64_t x_sp, int64_t y_sp, int digits) {
    int64_t dx_sp = x_sp - t->origin_x_sp;
    int64_t dy_sp = y_sp - t->origin_y_sp;
    int64_t least_sp = min_bp_sp(digits);
    bool moves_x = dx_sp >= least_sp || dx_sp <= -least_sp;
    bool moves_y = dy_sp >= least_sp || dy_sp <= -least_sp;
    if (!moves_x && !moves_y) {
        return;
    }
    put(c, "1 0 0 1 ");
    int64_t moved_x_sp = put_bp(c, dx_sp, digits);
    put(c, " ");
    int64_t moved_y_sp = put_bp(c, dy_sp, digits);
    put(c, " cm\n");
    t->origin_x_sp += moved_x_sp;
    t->origin_y_sp += moved_y_sp;
    t->ctm_x_sp += moved_x_sp;
    t->ctm_y_sp += moved_y_sp;
}

/* A fraction written with at most `decimals` decimals, the zeros at the end left out (a native font's colour and effects). */
static void put_fraction(StrBuf *c, double value, int decimals) {
    char text[64];
    snprintf(text, sizeof text, "%.*f", decimals, value);
    size_t n = strlen(text);
    if (strchr(text, '.') != NULL) {
        while (n > 0 && text[n - 1] == '0') {
            n -= 1;
        }
        if (n > 0 && text[n - 1] == '.') {
            n -= 1;
        }
    }
    text[n] = 0;
    if (strcmp(text, "-0") == 0) {
        put(c, "0");
        return;
    }
    put(c, text);
}

/* The name of the graphics state of a native font's alpha (the AA of color=RRGGBBAA, below FF) in the resources of a page or form */
static void put_alpha_name(StrBuf *c, uint32_t alpha) {
    strbuf_printf(c, "/NuTeXGsA%02X", (unsigned)alpha);
}

/* The drawing state of a native font with the color= or embolden= option, as xdvipdfmx draws it: what a text object is put in. */
typedef struct {
    bool group;                 /* the font has either option: */
    bool colored;               /* whether it has a colour, */
    uint32_t rgba;              /* the colour, RRGGBBAA, */
    int64_t embolden_u;         /* and its emboldening in millionths of a point (0 when it has none) */
} TextGroup;

/* xdvipdfmx's drawing of a native font with the color= or embolden= option: the colour as both the fill and the stroke colour, an
 * alpha below FF as a graphics state with /ca and /CA, and emboldening as text drawn filled and stroked (Tr 2) with a line width of
 * the option's value (points of the font's size, written as they are). The settings are made in a q ... Q of their own around the
 * text object (text_end writes the Q), so that nothing after it sees them. */
static void text_group_begin(StrBuf *c, TextState *t, const TextGroup *g) {
    t->group_open = g->group;
    t->group_rgba = g->rgba;
    t->group_colored = g->colored;
    t->group_embolden_u = g->embolden_u;
    if (!g->group) {
        return;
    }
    put(c, "q");
    if (g->colored) {
        double parts[3];
        parts[0] = (double)((g->rgba >> 24) & 0xFF) / 255.0;
        parts[1] = (double)((g->rgba >> 16) & 0xFF) / 255.0;
        parts[2] = (double)((g->rgba >> 8) & 0xFF) / 255.0;
        for (int which = 0; which < 2; ++which) {
            for (int k = 0; k < 3; ++k) {
                put(c, " ");
                put_fraction(c, parts[k], 8);
            }
            if (which == 0) {
                put(c, " RG");
            } else {
                put(c, " rg");
            }
        }
        uint32_t alpha = g->rgba & 0xFF;
        if (alpha != 0xFF) {
            put(c, " ");
            put_alpha_name(c, alpha);
            put(c, " gs");
        }
    }
    if (g->embolden_u != 0) {
        put(c, " 2 Tr ");
        put_fraction(c, (double)g->embolden_u / 1000000.0, 6);
        put(c, " w");
    }
    put(c, "\n");
}

/* Whether a glyph whose font draws as g goes in the text object that is open (the same colour and emboldening as its group) */
static bool text_group_fits(const TextState *t, const TextGroup *g) {
    if (t->group_open != g->group) {
        return false;
    }
    if (!g->group) {
        return true;
    }
    return t->group_rgba == g->rgba && t->group_colored == g->colored && t->group_embolden_u == g->embolden_u;
}

static void text_begin(StrBuf *c, TextState *t, int digits, const TextGroup *g) {
    origin_set(c, t, 0, 0, digits);
    text_group_begin(c, t, g);
    put(c, "BT\n");
    t->in_text = true;
    t->have_position = false;
    t->array_open = false;
    t->font_root = -1;
    t->font = -1;
    t->size_q = 0;
    t->matrix_ratio = 0;
    t->matrix_extend_u = EXTEND_ONE_U;
    t->matrix_slant_u = 0;
    t->line_x_sp = t->origin_x_sp;
    t->line_y_sp = t->origin_y_sp;
    t->pen_x_sp = t->origin_x_sp;
    t->pen_y_sp = t->origin_y_sp;
}

static void text_end(StrBuf *c, TextState *t) {
    if (!t->in_text) {
        return;
    }
    text_close_array(c, t);
    put_newline_if_needed(c);
    put(c, "ET\n");
    t->in_text = false;
    if (t->group_open) {
        put(c, "Q\n");
        t->group_open = false;
    }
}

static void put_string_char(StrBuf *c, int code) {
    if (code == '(' || code == ')' || code == '\\') {
        strbuf_append(c, '\\');
        strbuf_append(c, (uint8_t)code);
    } else if (code < 32 || code > 126) {
        strbuf_printf(c, "\\%03o", code);
    } else {
        strbuf_append(c, (uint8_t)code);
    }
}

/* What text_glyph needs of the font a glyph is in: worked out once for each font of a page (page_content keeps the last few
 * fonts), with each character's pen advance worked out at its first use. Everything here is a function of the font alone. */
enum { GLYPH_FONT_SLOTS = 4 };

typedef struct {
    long font;                  /* the font, or -1 for a slot that holds none */
    long root;                  /* the font it is written as (font_root) */
    bool is_ls;                 /* letterspaced: */
    int32_t ls_half_sp;         /* the move before each glyph, about half the room it adds (font_letterspace_move, page_content) */
    int64_t size_q;             /* its size as Tf writes it, in 10^-4 bp */
    int64_t z_sp;               /* the size that stands for (pdf_written_size) */
    int ratio;                  /* its expansion in thousandths (0 but for an expanded instance) */
    long pk_res;                /* a bitmap font (FX_PDF_PK): the fixed PK resolution; else 0 */
    bool native;                /* a native font: its codes are glyph ids, two bytes each */
    int32_t extend_u;           /* a native font's extend= and slant= options, in millionths (EXTEND_ONE_U and 0 without them) */
    int32_t slant_u;
    TextGroup group;            /* how a native font's color= and embolden= options draw it (text_group_begin) */
    uint8_t advance_known[32];  /* a bit for each code whose advance_sp is worked out */
    int64_t advance_sp[256];    /* how far a viewer's pen moves for the glyph, in sp of the unscaled text space */
} GlyphFont;

typedef struct {
    GlyphFont slots[GLYPH_FONT_SLOTS];
    size_t replace;             /* the slot the next font goes in when none holds it */
} GlyphFonts;

static void glyph_fonts_init(GlyphFonts *g) {
    for (size_t i = 0; i < GLYPH_FONT_SLOTS; ++i) {
        g->slots[i].font = -1;
    }
    g->replace = 0;
}

static GlyphFont *glyph_font_of(const TexState *s, GlyphFonts *g, long font) {
    for (size_t i = 0; i < GLYPH_FONT_SLOTS; ++i) {
        if (g->slots[i].font == font) {
            return &g->slots[i];
        }
    }
    GlyphFont *slot = &g->slots[g->replace];
    g->replace = (g->replace + 1) % GLYPH_FONT_SLOTS;
    const Font *glyph_font = font_of(s, font);
    slot->font = font;
    slot->root = font_root(s, font);
    slot->is_ls = glyph_font->is_ls != 0;
    slot->ls_half_sp = font_letterspace_move(s, font);
    slot->size_q = pdf_written_size(font_of(s, slot->root), &slot->z_sp);
    slot->ratio = 0;
    if (glyph_font->base1) {
        slot->ratio = glyph_font->ratio;
    }
    slot->pk_res = 0;
    if (cell_peek(s, FONTEXP_CELL(slot->root, FX_PDF_PK)) != 0) {
        slot->pk_res = pk_resolution_peek(s);
    }
    slot->native = font_of(s, slot->root)->ot != NULL;
    slot->extend_u = EXTEND_ONE_U;
    slot->slant_u = 0;
    memset(&slot->group, 0, sizeof slot->group);
    if (slot->native) {
        const OtFont *o = font_of(s, slot->root)->ot;
        double extend = 1.0;
        double slant = 0.0;
        double embolden = 0.0;
        otfont_effects(o, &extend, &slant, &embolden);
        slot->extend_u = (int32_t)llround(extend * 1000000.0);
        slot->slant_u = (int32_t)llround(slant * 1000000.0);
        /* (XeTeX hands the line width to xdvipdfmx as a 16.16 fixed-point number) */
        double embolden_fixed = (double)llround(embolden * 65536.0) / 65536.0;
        slot->group.embolden_u = llround(embolden_fixed * 1000000.0);
        uint32_t rgba = 0;
        slot->group.colored = otfont_colored(o, &rgba);
        if (slot->group.colored) {
            slot->group.rgba = rgba;
        }
        slot->group.group = slot->group.colored || slot->group.embolden_u != 0;
    }
    memset(slot->advance_known, 0, sizeof slot->advance_known);
    return slot;
}

/* The pen advance of a glyph: what its width in the /Widths of the font it is written as stands for (expanded: see the top of this
 * section). */
static int64_t glyph_advance_sp(const TexState *s, GlyphFont *g, int code) {
    bool cached = code >= 0 && code < 256;
    if (cached && (g->advance_known[code / 8] & (1u << (code % 8))) != 0) {
        return g->advance_sp[code];
    }
    int64_t advance_sp = 0;
    if (g->native) {
        /* the /W entry (pdfotf.c) at the written size */
        long tenths = otf_width_tenths(font_of(s, g->root), (uint32_t)code);
        advance_sp = round_scaled((int64_t)tenths * g->z_sp, 1, power_of_ten[TJ_WIDTH_DECIMALS]);
    } else if (g->pk_res != 0) {
        /* a bitmap font: pdfTeX moves by getpkcharwidth (adv_char_width) */
        const Font *root = font_of(s, g->root);
        const CharInfo *info = font_info_of(root, code);
        if (info != NULL && info->exists) {
            advance_sp = pk_char_advance_sp((int64_t)info->wd, g->z_sp, g->pk_res, num_digits);
        }
    } else if (g->ratio == 0) {
        pdf_width_tenths_sp(font_of(s, g->root), code, &advance_sp);
    } else if (g->is_ls) {
        /* an expanded letterspaced glyph (shown in the font it was made from): the /Widths entry of that font at z_sp
         * (rounded), scaled by the ratio (rounded) */
        long tenths = pdf_width_tenths(font_of(s, g->root), code);
        int64_t at_size_sp = round_scaled((int64_t)tenths * g->z_sp, 1, power_of_ten[TJ_WIDTH_DECIMALS]);
        advance_sp = round_scaled(at_size_sp, 1000 + g->ratio, 1000);
    } else {
        /* an expanded glyph: TeX's (expanded) width taken back to the unscaled text space (rounded), counted in tenths of a
         * thousandth of z_sp (pdfTeX's /Widths of the expanded instance, rounded), the length of that number at z_sp (rounded)
         * scaled again (rounded) */
        const CharInfo *info = font_info_of(font_of(s, g->font), code);
        if (info != NULL && info->exists && g->z_sp > 0) {
            int64_t unscaled_sp = round_scaled((int64_t)info->wd, 1000, 1000 + g->ratio);
            int64_t unused_sp = 0;
            int64_t tenths = scaled_quotient(unscaled_sp, g->z_sp, TJ_WIDTH_DECIMALS, &unused_sp);
            int64_t at_size_sp = round_scaled(tenths * g->z_sp, 1, power_of_ten[TJ_WIDTH_DECIMALS]);
            advance_sp = round_scaled(at_size_sp, 1000 + g->ratio, 1000);
        }
    }
    if (cached) {
        g->advance_sp[code] = advance_sp;
        g->advance_known[code / 8] |= (uint8_t)(1u << (code % 8));
    }
    return advance_sp;
}

/* The font a glyph is shown in as far as the arrays of a line go: a letterspaced font shows its glyphs in the font it was made from
 * (pdfTeX's letterspaced font is virtual: its packets set the base font's characters). */
static long shown_font(const TexState *s, long f) {
    long at = f;
    for (int depth = 0; depth < 16 && at >= 0; ++depth) {
        const Font *x = font_of(s, at);
        if (!x->is_ls || x->src1 == 0) {
            return at;
        }
        at = (long)x->src1 - 1;
    }
    return at;
}

/* Whether two glyphs' fonts are one font as far as the arrays of a line go: the same shown font, or expanded instances of one TFM
 * name, size and ratio (pdfTeX keeps one such instance, shared by every font of that file and size set up for expansion, see
 * font_expanded), but for the instances an expanded virtual font makes for itself (Font.vf1). A copy (\pdfcopyfont) is a font of its
 * own. */
static bool same_glyph_font(const TexState *s, long a, long b) {
    if (a < 0 || b < 0) {
        return a == b;
    }
    long shown_a = shown_font(s, a);
    long shown_b = shown_font(s, b);
    if (shown_a == shown_b) {
        return true;
    }
    const Font *x = font_of(s, shown_a);
    const Font *y = font_of(s, shown_b);
    if (x->base1 == 0 || y->base1 == 0) {
        return false;
    }
    if (x->ratio != y->ratio || x->size != y->size) {
        return false;
    }
    if (x->vf1 != y->vf1 || x->vf_local != y->vf_local) {
        return false;                       /* an expanded virtual font's own instances (Font.vf1) */
    }
    return strcmp(x->name, y->name) == 0;
}

/* One glyph, at (x_sp, y_sp) from the page's lower left corner, where TeX put it. */
static void text_glyph(const TexState *s, StrBuf *c, TextState *t, const int *font_num, GlyphFont *g, int code, int64_t x_sp,
                       int64_t y_sp, int digits) {
    long root = g->root;
    int ratio = g->ratio;
    /* fonts of one TFM name share a font dictionary (pdf_assemble), so a change between two of them at one size is no change */
    bool font_changes = t->size_q != g->size_q;
    if (t->font_root != root) {
        if (t->font_root < 0) {
            font_changes = true;
        } else if (strcmp(font_of(s, t->font_root)->name, font_of(s, root)->name) != 0) {
            font_changes = true;
        }
    }
    int64_t min_v_sp = min_bp_sp(digits);
    int64_t off_baseline_sp = y_sp - t->pen_y_sp;
    if (off_baseline_sp < 0) {
        off_baseline_sp = -off_baseline_sp;
    }
    bool new_position = !t->have_position || off_baseline_sp >= min_v_sp || ratio != t->matrix_ratio;
    if (g->extend_u != t->matrix_extend_u || g->slant_u != t->matrix_slant_u) {
        new_position = true;
    }
    int64_t movement = 0;
    int64_t movement_sp = 0;
    if (!new_position && g->z_sp <= 0) {
        new_position = true;                    /* a font of size 0 has no thousandths to count in */
    }
    if (!new_position && g->extend_u <= 0) {
        new_position = true;                    /* (a native font extended by 0 or mirrored: every glyph has a Tm of its own) */
    }
    if (!new_position) {
        int64_t gap_sp = x_sp - t->pen_x_sp;
        if (ratio == 0 && g->extend_u == EXTEND_ONE_U) {
            movement = scaled_quotient(gap_sp, g->z_sp, TJ_NUMBER_DECIMALS, &movement_sp);
        } else if (ratio == 0) {
            /* a native font's extend=: the gap is taken to the unextended text space (rounded), counted in thousandths of z_sp,
             * and the number stands for that length extended again (rounded) */
            int64_t unextended_gap_sp = round_scaled(gap_sp, EXTEND_ONE_U, g->extend_u);
            int64_t unextended_back_sp = 0;
            movement = scaled_quotient(unextended_gap_sp, g->z_sp, TJ_NUMBER_DECIMALS, &unextended_back_sp);
            movement_sp = round_scaled(unextended_back_sp, g->extend_u, EXTEND_ONE_U);
        } else {
            /* a scaled matrix: the gap is taken to the unscaled text space (rounded), counted in thousandths of z_sp, and
             * the number stands for its length at z_sp (rounded) scaled back (rounded), as a glyph's width does */
            int64_t unscaled_gap_sp = round_scaled(gap_sp, 1000, 1000 + ratio);
            int64_t unused_sp = 0;
            movement = scaled_quotient(unscaled_gap_sp, g->z_sp, TJ_NUMBER_DECIMALS, &unused_sp);
            int64_t at_size_sp = round_scaled(movement * g->z_sp, 1, power_of_ten[TJ_NUMBER_DECIMALS]);
            movement_sp = round_scaled(at_size_sp, 1000 + ratio, 1000);
        }
        if (movement >= TJ_NUMBER_LIMIT || movement <= -TJ_NUMBER_LIMIT) {
            new_position = true;
        }
    }
    /* a glyph of another font than the last one's begins a new array, whether or not a Tf is needed */
    if (new_position || font_changes || !same_glyph_font(s, t->font, g->font)) {
        text_close_array(c, t);
    }
    t->font = g->font;
    if (font_changes) {
        strbuf_printf(c, "/F%d ", font_num[root]);
        put_decimal(c, g->size_q, TJ_SIZE_DECIMALS);
        put(c, " Tf");
        t->font_root = root;
        t->size_q = g->size_q;
    }
    if (new_position) {
        bool matrix = ratio != 0 || t->matrix_ratio != 0;
        bool native_matrix = g->extend_u != EXTEND_ONE_U || g->slant_u != 0 || t->matrix_extend_u != EXTEND_ONE_U ||
                             t->matrix_slant_u != 0;
        put(c, " ");
        if (native_matrix) {
            /* xdvipdfmx's text matrix of a native font's extend= and slant= options */
            put_fraction(c, (double)g->extend_u / 1000000.0, 6);
            put(c, " 0 ");
            put_fraction(c, (double)g->slant_u / 1000000.0, 6);
            put(c, " 1 ");
            t->line_x_sp = t->origin_x_sp + put_bp(c, x_sp - t->origin_x_sp, digits);
            put(c, " ");
            t->line_y_sp = t->origin_y_sp + put_bp(c, y_sp - t->origin_y_sp, digits);
            put(c, " Tm");
        } else if (matrix) {
            put_decimal(c, 1000 + ratio, TJ_SCALE_DECIMALS);
            put(c, " 0 0 1 ");
            t->line_x_sp = t->origin_x_sp + put_bp(c, x_sp - t->origin_x_sp, digits);
            put(c, " ");
            t->line_y_sp = t->origin_y_sp + put_bp(c, y_sp - t->origin_y_sp, digits);
            put(c, " Tm");
        } else {
            t->line_x_sp += put_bp(c, x_sp - t->line_x_sp, digits);
            put(c, " ");
            t->line_y_sp += put_bp(c, y_sp - t->line_y_sp, digits);
            put(c, " Td");
        }
        t->matrix_ratio = ratio;
        t->matrix_extend_u = g->extend_u;
        t->matrix_slant_u = g->slant_u;
        t->pen_x_sp = t->line_x_sp;
        t->pen_y_sp = t->line_y_sp;
        t->have_position = true;
        movement = 0;
        movement_sp = 0;
    }
    if (!t->array_open) {
        put(c, " [");
        t->array_open = true;
        if (movement != 0) {
            put_int(c, (long)-movement);
        }
        put(c, "(");
    } else if (movement != 0) {
        put(c, ")");
        put_int(c, (long)-movement);
        put(c, "(");
    }
    t->pen_x_sp += movement_sp;
    if (t->places != NULL) {
        /* where the viewer draws it: the text space begins at the translation of the graphics state, not at the origin */
        int64_t drawn_x_sp = t->pen_x_sp - t->origin_x_sp + t->ctm_x_sp;
        int64_t drawn_y_sp = t->pen_y_sp - t->origin_y_sp + t->ctm_y_sp;
        t->places->glyph(t->places->arg, t->op_index, root, code, drawn_x_sp, drawn_y_sp, g->z_sp, ratio);
    }
    if (g->native) {
        put_string_char(c, code / 256);
        put_string_char(c, code % 256);
    } else {
        put_string_char(c, code);
    }
    int64_t advance_sp = glyph_advance_sp(s, g, code);
    if (g->extend_u != EXTEND_ONE_U) {
        advance_sp = round_scaled(advance_sp, g->extend_u, EXTEND_ONE_U);
    }
    t->pen_x_sp += advance_sp;
}

/* pdfTeX strokes rules up to one bp thick, testing height first. Centre the stroke
 * in sp before rounding to the output grid: rounding the edges instead moves fraction bars. */
#define ONE_BP_SP ((ONE_HUNDRED_BP_SP + 50) / 100)
static void stroke_rule(StrBuf *c, const POp *op, int64_t x_sp, int64_t y_sp, int digits) {
    int64_t cx = x_sp;
    int64_t cy = y_sp;
    int64_t thickness = op->h;
    if (op->h <= ONE_BP_SP) {
        cy += op->h / 2;
    } else {
        cx += op->w / 2;
        thickness = op->w;
    }
    put(c, "q\n1 0 0 1 ");
    put_bp(c, cx, digits);
    put(c, " ");
    put_bp(c, cy, digits);
    put(c, " cm\n[]0 d 0 J ");
    put_bp(c, thickness, digits);
    put(c, " w 0 0 m ");
    if (op->h <= ONE_BP_SP) {
        put_bp(c, op->w, digits);
        put(c, " 0");
    } else {
        put(c, "0 ");
        put_bp(c, op->h, digits);
    }
    put(c, " l S\nQ\n");
}

/* The content stream of one page; with `places`, each glyph and rule is also told to it as it is written (pdf_page_places). */
static void page_content_walk(TexState *s, const PdfItem *it, StrBuf *c, const int *font_num, const PdfPlaceSink *places) {
    TextState text;
    memset(&text, 0, sizeof text);
    text.font_root = -1;
    text.places = places;
    int depth = 0;
    int saved_cap = 0;              /* the translations of the graphics state at each open q, two each (x, y), for its Q */
    int64_t *saved_ctm_sp = NULL;
    int digits = page_digits(it->digits);
    num_digits = digits;
    double unit = 1.0;
    for (int i = 0; i < num_digits; ++i) {
        unit *= 10.0;
    }
    GlyphFonts glyph_fonts;
    glyph_fonts_init(&glyph_fonts);
    for (size_t k = 0; k < it->nops; ++k) {
        const POp *op = PDF_OP(it, k);
        text.op_index = k;
        int64_t gx_sp = (int64_t)op->x;
        GlyphFont *g = NULL;
        if (op->kind == PO_CHAR) {
            g = glyph_font_of(s, &glyph_fonts, op->font);
            if (g->is_ls) {
                gx_sp += g->ls_half_sp;             /* a letterspaced glyph sits about in the middle of the room it is given */
            }
        }
        int64_t x_sp = (int64_t)it->h_origin + gx_sp;
        int64_t y_sp = (int64_t)it->height - ((int64_t)it->v_origin + (int64_t)op->y);
        /* where a rule, an image or a form goes, from the origin (pdfTeX's pdf_x and pdf_y), on the grid of the digits */
        double x_true_bp = (double)(x_sp - text.origin_x_sp) * BP_PER_SP;
        double y_true_bp = (double)(y_sp - text.origin_y_sp) * BP_PER_SP;
        double X = floor(x_true_bp * unit + 0.5) / unit;
        double Y = floor(y_true_bp * unit + 0.5) / unit;
        switch (op->kind) {
        case PO_CHAR: {
            if (text.in_text && !text_group_fits(&text, &g->group)) {
                text_end(c, &text);
            }
            if (!text.in_text) {
                text_begin(c, &text, digits, &g->group);
            }
            text_glyph(s, c, &text, font_num, g, op->code, x_sp, y_sp, digits);
            break;
        }
        case PO_REFXFORM: case PO_REFXIMAGE: {
            text_end(c, &text);
            put(c, "q\n");
            if (op->kind == PO_REFXFORM) { put(c, "1 0 0 1 "); put_num(c, X); put(c, " "); put_num(c, Y); put(c, " cm\n"); }
            else if (op->mode == 1) {
                /* a page of a PDF: its natural size in sp (op->d by op->m) scaled to the size asked for, in millionths (pdfTeX's
                 * out_image: ext_xn_over_d(width, 10^6, image_width), printed with six decimals) */
                put_scale_millionths(c, ext_xn_over_d(op->w, 1000000, op->d));
                put(c, " 0 0 ");
                put_scale_millionths(c, ext_xn_over_d(op->h, 1000000, op->m));
                put(c, " ");
                put_num(c, X); put(c, " "); put_num(c, Y); put(c, " cm\n");
            } else {
                put_num(c, op->w * BP_PER_SP); put(c, " 0 0 "); put_num(c, op->h * BP_PER_SP); put(c, " ");
                put_num(c, X); put(c, " "); put_num(c, Y); put(c, " cm\n");
            }
            if (op->kind == PO_REFXFORM) {
                strbuf_printf(c, "/Fm%d Do\nQ\n", op->font);
            } else {
                strbuf_printf(c, "/Im%d Do\nQ\n", op->font);
            }
            break;
        }
        case PO_RULE: {
            text_end(c, &text);
            if (!s->unicode && (op->h <= ONE_BP_SP || op->w <= ONE_BP_SP)) {
                stroke_rule(c, op, x_sp - text.origin_x_sp, y_sp - text.origin_y_sp, digits);
            } else {
                put_num(c, X);
                put(c, " ");
                put_num(c, Y);
                put(c, " ");
                put_num(c, op->w * BP_PER_SP);
                put(c, " ");
                put_num(c, op->h * BP_PER_SP);
                put(c, " re f\n");
            }
            if (places != NULL) {
                double ctm_x_bp = (double)text.ctm_x_sp * BP_PER_SP;
                double ctm_y_bp = (double)text.ctm_y_sp * BP_PER_SP;
                places->rule(places->arg, k, ctm_x_bp + X, ctm_y_bp + Y, op->w * BP_PER_SP, op->h * BP_PER_SP);
            }
            break;
        }
        case PO_SAVE:
            text_end(c, &text);
            origin_set(c, &text, x_sp, y_sp, digits);
            put(c, "q\n");
            if (depth == saved_cap) {
                if (saved_cap == 0) {
                    saved_cap = 8;
                } else {
                    saved_cap = 2 * saved_cap;
                }
                saved_ctm_sp = xrealloc(saved_ctm_sp, 2 * saved_cap * sizeof *saved_ctm_sp);
            }
            saved_ctm_sp[2 * depth] = text.ctm_x_sp;
            saved_ctm_sp[2 * depth + 1] = text.ctm_y_sp;
            ++depth;
            break;
        case PO_RESTORE:
            text_end(c, &text);
            origin_set(c, &text, x_sp, y_sp, digits);   /* pdfTeX moves the origin for an unmatched \pdfrestore too */
            if (depth > 0) {
                put(c, "Q\n");
                --depth;
                text.ctm_x_sp = saved_ctm_sp[2 * depth];
                text.ctm_y_sp = saved_ctm_sp[2 * depth + 1];
            }                                           /* an unmatched \pdfrestore draws nothing (pdfTeX warned) */
            break;
        case PO_SETMATRIX:
            text_end(c, &text);
            origin_set(c, &text, x_sp, y_sp, digits);
            strbuf_append_bytes(c, it->text + op->off, op->len);
            put(c, " 0 0 cm\n");
            break;
        case PO_LITERAL:
            if (op->mode == 2) {                         /* direct: as it is, inside the text object if there is one; the array ends first */
                text_close_array(c, &text);
                put_newline_if_needed(c);
                strbuf_append_bytes(c, it->text + op->off, op->len);
                put(c, "\n");
            } else {
                text_end(c, &text);
                if (op->mode == 1) {                      /* page: as it is, in the coordinates of the origin as it stands */
                    strbuf_append_bytes(c, it->text + op->off, op->len);
                    put(c, "\n");
                } else if (op->mode == 3) {
                    /* xdvipdfmx's pdf:econtent: its Q gives back a state whose origin is the reference point (page.c, ship_dvipdfmx) */
                    strbuf_append_bytes(c, it->text + op->off, op->len);
                    put(c, "\n");
                    text.ctm_x_sp += x_sp - text.origin_x_sp;
                    text.ctm_y_sp += y_sp - text.origin_y_sp;
                    text.origin_x_sp = x_sp;
                    text.origin_y_sp = y_sp;
                } else {                                  /* default: the origin moves to the reference point and stays there */
                    origin_set(c, &text, x_sp, y_sp, digits);
                    strbuf_append_bytes(c, it->text + op->off, op->len);
                    put(c, "\n");
                }
            }
            break;
        default: break;
        }
    }
    text_end(c, &text);
    while (depth > 0) {
        put(c, "Q\n");
        depth -= 1;
    }
    free(saved_ctm_sp);
}

static void page_content(TexState *s, const PdfItem *it, StrBuf *c, const bool *font_used, const int *font_num) {
    (void)font_used;
    page_content_walk(s, it, c, font_num, NULL);
}

/* (glyphs.c, roadmap 5.75) Where the content stream of `page` draws its glyphs and rules: the stream is made as the writer makes it
 * (into a scratch buffer) and `sink` is told each placement in order. The font numbers of the Tf operators do not matter here and
 * are all 0; the writer's \pdfdecimaldigits of the thread is put back. */
void pdf_page_places(TexState *s, const PdfItem *page, const PdfPlaceSink *sink) {
    int *font_num = xcalloc(s->nfonts + 1, sizeof *font_num);
    int saved_digits = num_digits;
    StrBuf scratch = {0};
    page_content_walk(s, page, &scratch, font_num, sink);
    strbuf_free(&scratch);
    num_digits = saved_digits;
    free(font_num);
}

/* (glyphs.c) A length of the page's /MediaBox as the file writes it (put_num at the page's digits), back in sp. */
int64_t pdf_page_box_sp(const PdfItem *page, int32_t length_sp) {
    int digits = page_digits(page->digits);
    double unit = 1.0;
    for (int i = 0; i < digits; ++i) {
        unit *= 10.0;
    }
    double written_bp = floor((double)length_sp * BP_PER_SP * unit + 0.5) / unit;
    return (int64_t)llround(written_bp / BP_PER_SP);
}

/* (glyphs.c) The outlines of a font as the writer embeds them: the program and file of the font it is written as (font_root), the
 * glyph each code means, and the map line's transforms. False, with the reason in out->why, when it cannot be embedded. */
bool pdf_font_outline_source(TexState *s, long font, PdfOutlineSource *out) {
    memset(out, 0, sizeof *out);
    pdf_state(s);
    const Font *tf = font_of(s, font_root(s, font));
    PdfFont *pf = font_lookup(s, tf->name);
    out->tfm = pf->tfm;
    if (!pf->ok) {
        out->why = pf->why;
        return false;
    }
    out->program = pf->program;
    out->program_len = pf->program_len;
    out->file_name = pf->pfb_name;
    out->slant = pf->slant;
    out->extend = pf->extend;
    for (int code = 0; code < 256; ++code) {
        out->names[code] = char_glyph_name(pf, code);
    }
    return true;
}

/* ---- the cache of serialised objects (derived data) ----
 *
 * The heavy objects of the file are the content stream of each page (generated, then deflated) and the embedded font
 * programs (deflated). Both are pure functions of their inputs, so the bytes are kept from one build to the next:
 *   a page's content object: keyed on the PdfItem's full content (pdf_item_equal, after a hash) and on the font numbers
 *       of the fonts the page uses (the numbering is by first use in the whole document and so can change);
 *   a font program object: keyed on the font (an identity-table entry: its .pfb never changes in a run) and the
 *       compression level;
 *   an image (\pdfximage, the objects of an included PDF page with it): keyed on the PdfItem's full content, the numbers of
 *       its objects and the compression level.
 * A hash only rejects: an entry is used when the full comparison passes. Entries not used by a build are dropped. The
 * file's /ID is an MD5 of the MD5s of its leaves (see "the /ID" and the deviations), so that the unchanged bulk of the file
 * is never read again, only written. */
/* An object of a page's span: its number, where it begins in the span, and whether it was numbered in sequence (the next number
 * after the last one given out) or under a number chosen before (a reserved page dictionary, an annotation numbered by TeX). */
typedef struct {
    size_t num;
    size_t off;
    bool sequential;
} SpanObj;

/* A block of objects that follow the pages, kept from the last file (roadmap 5.77): its bytes (written as a blob), the objects in it
 * at their offsets, and its key: every input its bytes were made from, as bytes, compared in full before the block is used again.
 * A page's destinations, the outline entries and the name tree are such blocks. */
typedef struct {
    bool valid;
    uint8_t *key;
    size_t key_length;
    uint8_t *bytes;
    size_t length;
    uint8_t digest[16];
    SpanObj *objs;
    size_t nobjs;
} ObjBlock;

static void obj_block_free(ObjBlock *b) {
    free(b->key);
    free(b->bytes);
    free(b->objs);
    memset(b, 0, sizeof *b);
}

typedef struct {
    PdfItem *item;
    int32_t *fid; int *fnum; size_t nf;
    uint8_t *body; size_t len; uint8_t digest[16];
    bool used;
    size_t next;                    /* chain in the bucket, index + 1 */
    /* The page's span: its dictionary and annotation objects as the last file wrote them (small bytes; roadmap 5.53), with the numbers
     * they were written for. Besides the item and the fonts' numbers (the key of the entry) they depend only on the page's content
     * stream and dictionary numbers, the number before its first continued link, the page tree's number and the object number of
     * each of its fonts; all of them are compared before the span is used. Not kept in a saved session. */
    bool span_valid;
    bool span_reserved;             /* the dictionary's number was reserved (\pdfpageref), not given in sequence */
    uint8_t *span;
    size_t span_len;
    size_t span_cobj, span_dobj, span_cont, span_pages;
    size_t *span_font_obj;          /* nf entries: the object number of each of the page's fonts */
    SpanObj *span_objs;
    size_t span_nobjs;
    uint8_t span_digest[16];        /* the MD5 of the span (it goes into the file as a blob) */
    /* the page's leaf of the /ID: the MD5 of its input ("N 0 obj" of the content stream, the digests of the content stream and of the
     * span), made when the span was written, for the numbers of the span (cobj among them) and this entry's content stream */
    uint8_t leaf[16];
    bool leaf_valid;
    /* the page's named and numbered destinations as the last file wrote them (key: the page dictionary's number and the number
     * each destination was written under, 0 for one left out because an earlier one has its name) */
    ObjBlock dests;
} PageEnt;

static void page_span_free(PageEnt *e) {
    free(e->span);
    free(e->span_font_obj);
    free(e->span_objs);
    e->span = NULL;
    e->span_font_obj = NULL;
    e->span_objs = NULL;
    e->span_len = 0;
    e->span_nobjs = 0;
    e->span_valid = false;
    e->leaf_valid = false;
}
/* A font block: the identity it was made for (every field that its bytes depend on, compared in full) and the bytes. */
typedef struct {
    char *tfm;                      /* the PdfFont, by its TFM name (one PdfFont per name; its index depends on the order fonts were met) */
    int level;                      /* \pdfcompresslevel */
    long tfont;                     /* the TeX font whose widths were written */
    size_t obj, desc_obj;           /* the object numbers in it and the descriptor it refers to */
    size_t tu_obj;                  /* the object number of its ToUnicode CMap that the dictionary names, or 0 */
    bool owner, subset;             /* it holds the program; the program is a subset */
    bool all_glyphs;                /* the program keeps every glyph (an included figure's font asked for it whole) */
    char tag[T1_TAG_LENGTH + 1];    /* the subset tag in the names */
    uint8_t chars[32];              /* the character codes of the font that are shown */
    uint8_t enc_chars[32];          /* the character codes of every font with the same .enc file */
    uint8_t *names;                 /* an owner's glyph names (NUL-ended, sorted), names_length bytes */
    size_t names_length;
    uint8_t *attr;                  /* the \pdffontattr text at the end of its dictionary, attr_length bytes (NULL for none) */
    size_t attr_length;
    uint8_t *body;
    size_t len;
    uint8_t digest[16];
    size_t offs[3];                 /* the offsets of the objects in body */
    bool used;
} FontEnt;

/* A native font's objects (otf_font_write): the identity they were made for, every input their bytes depend on, compared in full
 * (the font file by its blob, which is equal for equal bytes and lives as long as the state, and the face in it; the font's name,
 * which the subset tag is made from; the glyphs shown; the first object number; \pdfcompresslevel), and the bytes. Making them
 * subsets and deflates the font program, which a build that shows the same glyphs of the font need not do again. */
typedef struct {
    uint32_t blob;
    int index;
    char *name;
    uint8_t *glyphs;                /* OTF_GLYPH_BITS bytes */
    size_t first_object;
    int level;
    uint8_t *body;
    size_t len;
    size_t offsets[OTF_OBJECTS];    /* where each object begins in body */
    bool used;
} OtfEnt;

static void otf_ent_free(OtfEnt *e) {
    free(e->name);
    free(e->glyphs);
    free(e->body);
}

/* A ToUnicode CMap object: the text it was made from (the whole identity of the stream, which depends on the glyph table as it is
 * when the file is written), the compression level and the object number in its header, and the bytes. The text is found again
 * without making it when the inputs it was last made from come again under the same glyph table: the font's TFM name, ordering
 * and glyph names (`inputs`, compared in full) and the table generation of the cache (`generation`, which changes whenever the
 * table's bytes do). */
typedef struct {
    uint8_t *text;
    size_t text_length;
    uint8_t *inputs;
    size_t inputs_length;
    uint64_t generation;
    int level;
    size_t obj;
    uint8_t *body;
    size_t len;
    uint8_t digest[16];
    bool used;
} TuEnt;

/* An image: the item and every number its bytes depend on besides it, the bytes (all of its objects, one after the other) and where each
 * object begins in them. */
typedef struct {
    PdfItem *item;
    int level;
    long num, num2, count0;
    uint8_t *body;
    size_t len;
    uint8_t digest[16];
    size_t nobj;
    size_t objnum[2];               /* (a raster image: its soft mask and itself) */
    size_t *pdf_off;                /* an included PDF page: its count0 objects, then itself */
    size_t off[2];
    bool used;
} ImgEnt;

/* An entry of the stream memo (see "the stream memo" below). */
typedef struct {
    uint8_t *plain;
    size_t plain_length;
    uint8_t *packed;
    size_t packed_length;
    int level;                      /* 1 to 9 */
    PdfStreamKind kind;             /* the kind of stream that made it (for the statistics: it is not part of the identity) */
    uint64_t hash;                  /* of the plain bytes: it narrows the search, never decides */
    uint64_t last_use;              /* the file (memo_clock) that last used it */
    bool unverified;                /* put back from a saved session: inflated and compared with plain before its first use */
    size_t next;                    /* chain in the bucket, index + 1 */
} MemoEnt;

/* A region of the /ID's input (the bytes before the first page, or those after the last) as the last file had it: its bytes and the
 * digest of each block of ID_BLOCK_BYTES of them (the last block may be shorter). See "the /ID". */
typedef struct {
    uint8_t *bytes;
    size_t length, cap;
    uint8_t (*digests)[16];
    size_t ndigests, digests_cap;
} IdRegion;

static void id_region_free(IdRegion *r) {
    free(r->bytes);
    free(r->digests);
    memset(r, 0, sizeof *r);
}

static void *carried_copy(const void *p, size_t bytes);

/* `from` copied into `to` (empty): the region of a repack's old state (pdf_cache_carry_over) */
static void id_region_copy(IdRegion *to, const IdRegion *from) {
    to->bytes = carried_copy(from->bytes, from->length);
    to->length = from->length;
    to->cap = from->length;
    to->digests = carried_copy(from->digests, from->ndigests * sizeof *from->digests);
    to->ndigests = from->ndigests;
    to->digests_cap = from->ndigests;
}

/* The destination names of the last file, in the order they were found (each name's length and bytes, one after the other), and the
 * order the name tree put them in: when the names of a file are the same, in the same order, compared in full, their sorted order is
 * too (the names are distinct). */
typedef struct {
    uint8_t *keys;
    size_t keys_length, keys_cap;
    size_t count;
    size_t *order;                  /* count entries: the position, in the order found, of each name in sorted order */
    size_t order_cap;
    bool valid;
} NamesMemo;

static void names_memo_free(NamesMemo *m) {
    free(m->keys);
    free(m->order);
    memset(m, 0, sizeof *m);
}

struct PdfCache {
    PageEnt *pages; size_t npages, pcap;
    size_t *buckets; size_t nb;
    FontEnt *fonts; size_t nfonts, fcap;
    OtfEnt *otfs; size_t notfs, otfcap;
    TuEnt *tus; size_t ntus, tucap;
    /* the glyph table of the last build that made ToUnicode CMaps, as bytes (the format's entries, then the document's, in order)
     * and its generation, counted up whenever the bytes differ from the build before */
    uint8_t *tu_table; size_t tu_table_length; uint64_t tu_generation;
    ImgEnt *imgs; size_t nimgs, imgcap;
    /* the stream memo: its entries, their buckets (memo_nb, a power of two, or 0), the bytes they hold, the budget for them (read
     * once, memo_budget_known), and the number of the file being written (each file counts one up) */
    MemoEnt *memo; size_t nmemo, memocap;
    size_t *memo_buckets; size_t memo_nb;
    size_t memo_bytes, memo_budget;
    bool memo_budget_known;
    uint64_t memo_clock;
    long memo_evicted, memo_refused;
    /* the /ID's input before the first page and after the last as the last file had them, with the digest of each block (see
     * "the /ID") */
    IdRegion id_head, id_tail;
    /* the destination names of the last file in the order they were found, and the order the name tree sorted them in (see
     * names_sorted) */
    NamesMemo names;
    /* the outline entries and the name tree of the last file (see write_extras); the outline items the key names are held */
    ObjBlock outlines;
    PdfItem **outline_items;
    size_t noutline_items;
    ObjBlock name_tree;
    /* the buffers of the last file (its small bytes, cross-reference entries and blobs), given back once it was written: the next
     * file is assembled in them, not in new memory that the system has to give it page by page again */
    StrBuf spare_out;
    XRef *spare_x;
    size_t spare_xcap;
    Ins *spare_ins;
    size_t spare_icap;
};

/* Mixes n bytes into h, eight at a time (derived data: the hash only rejects, so any function of the bytes would do). */
static uint64_t hash_mix(uint64_t h, const void *p, size_t n) {
    const uint8_t *q = p;
    size_t i = 0;
    while (i + 8 <= n) {
        uint64_t x = 0;
        memcpy(&x, q + i, sizeof x);
        h = (h ^ x) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
        i += 8;
    }
    while (i < n) {
        h = (h ^ q[i]) * 1099511628211ull;
        i += 1;
    }
    return h;
}

static uint64_t item_hash_compute(const PdfItem *it) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < it->nops; ++i) {
        h = hash_mix(h, PDF_OP(it, i), sizeof(POp));
    }
    h = hash_mix(h, it->text, it->ntext);
    h = hash_mix(h, &it->width, sizeof it->width);
    h = hash_mix(h, &it->height, sizeof it->height);
    h = hash_mix(h, &it->compress, sizeof it->compress);
    h = hash_mix(h, &it->digits, sizeof it->digits);
    return h;
}

static uint64_t item_hash(PdfItem *it) {
    if (it->hashed) {
        return it->hash;
    }
    it->hash = item_hash_compute(it);
    it->hashed = true;
    return it->hash;
}

/* ---- far pages (pdfout.h, docs/tex-core-roadmap.md 5.87) ---- */

/* The items that hold a record of the far store, so that compaction can move every record that is still referred to. Process state
 * (record.c's list), like the store. */
static PdfItem *far_list;
static size_t far_count;

static void far_register(PdfItem *it) {
    it->far_prev = NULL;
    it->far_next = far_list;
    if (far_list != NULL) {
        far_list->far_prev = it;
    }
    far_list = it;
    far_count += 1;
}

void pdf_far_register(PdfItem *it) {
    far_register(it);
}

static bool far_registered(const PdfItem *it) {
    return it->far_prev != NULL || far_list == it;
}

static void far_unregister(PdfItem *it) {
    if (it->far_prev != NULL) {
        it->far_prev->far_next = it->far_next;
    } else {
        far_list = it->far_next;
    }
    if (it->far_next != NULL) {
        it->far_next->far_prev = it->far_prev;
    }
    it->far_next = NULL;
    it->far_prev = NULL;
    far_count -= 1;
}

/* An operation of a far item: one of those that stayed (found by its position), never a glyph. */
const POp *pdf_op_far(const PdfItem *it, size_t i) {
    size_t lo = 0;
    size_t hi = it->nfull;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (it->full_pos[mid] < i) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < it->nfull && it->full_pos[lo] == i) {
        return &it->ops[lo];
    }
    fprintf(stderr, "NuTeX: This can't happen (a glyph of a far page read without its record, operation %zu of %zu)\n", i, it->nops);
    fflush(stderr);
    exit(99);
}

static bool far_said;

static bool far_refuse(PdfItem *it, const char *why) {
    if (!far_said) {
        fprintf(stderr, "NuTeX: the far store is damaged: %s (a page of %zu operations); the session is dropped and the document "
                "built again from its start\n", why, it->nops);
        far_said = true;
    }
    store_refuse();
    return false;
}

bool pdf_item_need(PdfItem *it) {
    if (!it->far) {
        return true;
    }
    if (store_broken()) {
        return false;
    }
    char why[512];
    uint8_t *data = store_get(&it->far_ref, why, sizeof why);
    if (data == NULL) {
        return far_refuse(it, why);
    }
    POp *all = xcalloc(it->nops + 1, sizeof *all);
    bool decoded = pdf_far_decode(data, it->far_ref.len, all, it->nops, (size_t)it->far_font_limit, it->ntext);
    free(data);
    if (!decoded) {
        free(all);
        return far_refuse(it, "a record does not decode as the page's operations");
    }
    /* packed again exactly as when it was shipped (pdf_item_pack is a function of the operations), then checked against what stayed */
    POp *kept = it->ops;
    uint32_t *kept_pos = it->full_pos;
    size_t kept_full = it->nfull;
    it->ops = all;
    it->cap = it->nops + 1;
    it->nfull = 0;
    it->nrows = 0;
    it->far = false;
    it->full_pos = NULL;
    pdf_item_pack(it);
    bool same = it->packed != NULL && it->nfull == kept_full;
    if (same && kept_full > 0) {
        same = memcmp(it->ops, kept, kept_full * sizeof *kept) == 0;
    }
    for (size_t k = 0; same && k < kept_full; ++k) {
        struct PackedOp q = it->packed[kept_pos[k]];
        same = q.row == UINT16_MAX && q.x == (int32_t)k;
    }
    if (same && it->hashed) {
        same = item_hash_compute(it) == it->hash;
    }
    if (!same) {
        /* (back as it was: far, with what stayed) */
        if (it->packed != NULL) {
            free(it->ops);
        } else {
            free(all);
        }
        free(it->packed);
        free(it->rows);
        it->packed = NULL;
        it->rows = NULL;
        it->nrows = 0;
        it->ops = kept;
        it->full_pos = kept_pos;
        it->nfull = kept_full;
        it->far = true;
        return far_refuse(it, "a record is not the page's (its operations or hash differ)");
    }
    free(kept);
    free(kept_pos);
    return true;
}

bool pdf_item_spill(PdfItem *it) {
    if (it->far || it->kind != PI_PAGE || it->packed == NULL || it->nfull > UINT32_MAX || it->nops > UINT32_MAX) {
        return false;
    }
    if (!it->hashed || !it->fonts_known || it->ref_ops_of != it->nops + 1) {
        return false;                       /* (the writer has not worked out its facts yet: the next file does) */
    }
    if (store_broken()) {
        return false;
    }
    int32_t limit = 0;
    for (size_t k = 0; k < it->nops; ++k) {
        const POp *op = PDF_OP(it, k);
        if (op->kind != PO_CHAR) {
            continue;                       /* (the font of another operation is an object or destination number: pdfout.h) */
        }
        if (op->font >= limit) {
            limit = op->font + 1;
        }
    }
    if (it->far_ref.file == 0) {
        size_t length = 0;
        uint8_t *data = pdf_far_encode(it, &length);
        StoreRef ref;
        bool put = store_put(data, length, &ref);
        free(data);
        if (!put) {
            return false;
        }
        it->far_ref = ref;
        far_register(it);
    }
    uint32_t *pos = xmalloc((it->nfull + 1) * sizeof *pos);
    for (size_t i = 0; i < it->nops; ++i) {
        struct PackedOp q = it->packed[i];
        if (q.row == UINT16_MAX) {
            pos[q.x] = (uint32_t)i;
        }
    }
    it->far_font_limit = limit;
    free(it->packed);
    free(it->rows);
    it->packed = NULL;
    it->rows = NULL;
    it->nrows = 0;
    it->full_pos = pos;
    it->far = true;
    return true;
}

size_t pdf_far_slice(TexState *s, size_t from, bool (*hot)(const void *context, long page), const void *context, double budget_ms) {
    struct PdfState *p = s->pdf;
    if (p == NULL) {
        return 0;
    }
    double t0 = now_ms();
    long page = 0;
    for (size_t i = 0; i < from && i < p->count; ++i) {
        if (p->items[i]->kind == PI_PAGE) {
            page += 1;
        }
    }
    size_t i = from;
    while (i < p->count) {
        PdfItem *it = p->items[i];
        i += 1;
        if (it->kind != PI_PAGE) {
            continue;
        }
        page += 1;
        if (it->far || hot(context, page)) {
            continue;
        }
        pdf_item_spill(it);
        if ((i & 15) == 0 && now_ms() - t0 >= budget_ms) {
            break;
        }
    }
    return i;
}

bool pdf_far_move(void) {
    for (PdfItem *it = far_list; it != NULL; it = it->far_next) {
        if (!store_move(&it->far_ref)) {
            return false;                   /* (the store is broken: the session drops it) */
        }
    }
    return true;
}

PdfFarStats pdf_far_stats(void) {
    PdfFarStats st;
    memset(&st, 0, sizeof st);
    for (const PdfItem *it = far_list; it != NULL; it = it->far_next) {
        st.items += 1;
        if (it->far) {
            st.far += 1;
        }
    }
    return st;
}

/* The operations of an item that refer to other objects or are objects of their own (annotations, destinations, references to
 * objects, forms and images) are a handful among thousands of characters and rules, and the writer looks for them several times
 * on every build. Their positions are found once per item and kept with it (derived data: an item does not change once it has
 * been shipped; should its operations have grown since, the positions are found again). */
static void item_ref_ops(PdfItem *it) {
    if (it->ref_ops_of == it->nops + 1) {
        return;
    }
    if (it->far) {
        /* (a far item: every operation that is not a glyph stayed, in order; the positions of those that refer to something) */
        free(it->ref_ops);
        it->ref_ops = NULL;
        size_t n = 0;
        size_t obj_refs_far = 0;
        for (size_t k = 0; k < it->nfull; ++k) {
            if (it->ops[k].kind >= PO_REFOBJ) {
                n += 1;
            }
        }
        if (n > 0) {
            it->ref_ops = xmalloc(n * sizeof *it->ref_ops);
        }
        size_t at_far = 0;
        for (size_t k = 0; k < it->nfull; ++k) {
            int kind = it->ops[k].kind;
            if (kind >= PO_REFOBJ) {
                it->ref_ops[at_far] = it->full_pos[k];
                at_far += 1;
            }
            if (kind == PO_REFOBJ || kind == PO_REFXFORM || kind == PO_REFXIMAGE) {
                obj_refs_far += 1;
            }
        }
        it->nref_ops = n;
        it->nobj_refs = obj_refs_far;
        it->ref_ops_of = it->nops + 1;
        return;
    }
    size_t count = 0;
    for (size_t k = 0; k < it->nops; ++k) {
        if (PDF_OP(it, k)->kind >= PO_REFOBJ) {
            count += 1;
        }
    }
    free(it->ref_ops);
    it->ref_ops = NULL;
    if (count > 0) {
        it->ref_ops = xmalloc(count * sizeof *it->ref_ops);
    }
    size_t at = 0;
    size_t obj_refs = 0;
    for (size_t k = 0; k < it->nops; ++k) {
        int kind = PDF_OP(it, k)->kind;
        if (kind >= PO_REFOBJ) {
            it->ref_ops[at] = (uint32_t)k;
            at += 1;
        }
        if (kind == PO_REFOBJ || kind == PO_REFXFORM || kind == PO_REFXIMAGE) {
            obj_refs += 1;
        }
    }
    it->nref_ops = count;
    it->nobj_refs = obj_refs;
    it->ref_ops_of = it->nops + 1;
}

/* The fonts an item shows characters in, in order of first use, and for each the characters it shows (see PdfItem). Reads only the
 * item and the fonts: item_facts runs it on the writer's threads. */
/* The fonts of an item as item_fonts_compute works them out (PdfItem's fonts, font_chars and font_glyphs) */
typedef struct {
    int32_t *fonts;
    uint8_t *chars;
    size_t count;
    uint64_t *glyphs;
    size_t nglyphs;
} ItemFonts;

static int compare_u64(const void *a, const void *b) {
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

static void item_fonts_compute(const TexState *s, const PdfItem *it, ItemFonts *out) {
    int32_t *fonts = NULL;
    uint8_t *chars = NULL;
    size_t count = 0;
    uint64_t *glyphs = NULL;
    size_t nglyphs = 0;
    size_t glyphs_cap = 0;
    for (size_t k = 0; k < it->nops; ++k) {
        if (PDF_OP(it, k)->kind != PO_CHAR) {
            continue;
        }
        int32_t root = (int32_t)font_root(s, PDF_OP(it, k)->font);        /* an expanded, copied or letterspaced font is written as its original */
        size_t found = count;
        for (size_t f = 0; f < count; ++f) {
            if (fonts[f] == root) {
                found = f;
                break;
            }
        }
        if (found == count) {
            fonts = xrealloc(fonts, (count + 1) * sizeof *fonts);
            chars = xrealloc(chars, (count + 1) * 32);
            memset(chars + count * 32, 0, 32);
            fonts[count] = root;
            count += 1;
        }
        unsigned code = PDF_OP(it, k)->code;
        if (code < 256) {
            chars[found * 32 + code / 8] |= (uint8_t)(1u << (code % 8));
        } else {
            if (nglyphs == glyphs_cap) {
                glyphs_cap = glyphs_cap * 2 + 64;
                glyphs = xrealloc(glyphs, glyphs_cap * sizeof *glyphs);
            }
            glyphs[nglyphs] = (uint64_t)found * 65536 + code;
            nglyphs += 1;
        }
    }
    /* (sorted, each once) */
    if (nglyphs > 1) {
        qsort(glyphs, nglyphs, sizeof *glyphs, compare_u64);
        size_t kept = 1;
        for (size_t k = 1; k < nglyphs; ++k) {
            if (glyphs[k] != glyphs[kept - 1]) {
                glyphs[kept] = glyphs[k];
                kept += 1;
            }
        }
        nglyphs = kept;
    }
    out->fonts = fonts;
    out->chars = chars;
    out->count = count;
    out->glyphs = glyphs;
    out->nglyphs = nglyphs;
}

static void item_fonts_install(PdfItem *it, const ItemFonts *f) {
    free(it->fonts);
    free(it->font_chars);
    free(it->font_glyphs);
    it->fonts = f->fonts;
    it->font_chars = f->chars;
    it->nfonts = f->count;
    it->font_glyphs = f->glyphs;
    it->nfont_glyphs = f->nglyphs;
    it->fonts_known = true;
}

/* The hash and the fonts of the items a file writes that have not been worked out yet (the pages and forms shipped since the last
 * file): on a warm build that moves text onto other pages, hundreds of new pages, each thousands of operations long. They are
 * worked out on the writer's threads into a fact per index, which reads the item and the fonts only (an item may stand twice in the
 * list, and is then worked out twice); this thread puts them in the items afterwards. */
typedef struct {
    PdfItem *item;
    bool want_hash;
    bool want_fonts;
    uint64_t hash;
    ItemFonts fonts;
} ItemFacts;

typedef struct {
    const TexState *s;
    ItemFacts *facts;
} ItemFactsWork;

static void item_facts_at(void *arg, size_t index) {
    ItemFactsWork *work = arg;
    ItemFacts *f = &work->facts[index];
    if (f->want_hash) {
        f->hash = item_hash_compute(f->item);
    }
    if (f->want_fonts) {
        item_fonts_compute(work->s, f->item, &f->fonts);
    }
}

/* The pages (hash and fonts) and the written forms (fonts) of the file. */
static void item_facts(const TexState *s, struct PdfState *p, const bool *emit) {
    ItemFacts *facts = xcalloc(p->count + 1, sizeof *facts);
    size_t count = 0;
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        bool want_hash = false;
        bool want_fonts = false;
        if (it->kind == PI_PAGE) {
            want_hash = !it->hashed;
            want_fonts = !it->fonts_known;
        } else if (it->kind == PI_XFORM && emit[i]) {
            want_fonts = !it->fonts_known;
        }
        if (!want_hash && !want_fonts) {
            continue;
        }
        if (it->far) {
            /* (a page is made far only once its facts are known, and a session saves them: 5.87) */
            fprintf(stderr, "NuTeX: This can't happen (a far page without its hash or fonts)\n");
            fflush(stderr);
            exit(99);
        }
        facts[count].item = it;
        facts[count].want_hash = want_hash;
        facts[count].want_fonts = want_fonts;
        count += 1;
    }
    ItemFactsWork work;
    work.s = s;
    work.facts = facts;
    run_parallel(count, item_facts_at, &work);
    for (size_t k = 0; k < count; ++k) {
        ItemFacts *f = &facts[k];
        PdfItem *it = f->item;
        if (f->want_hash && !it->hashed) {
            it->hash = f->hash;
            it->hashed = true;
        }
        if (f->want_fonts && !it->fonts_known) {
            item_fonts_install(it, &f->fonts);
        } else {
            free(f->fonts.fonts);               /* (the item stood earlier in the list and has its fonts) */
            free(f->fonts.chars);
            free(f->fonts.glyphs);
        }
    }
    free(facts);
}

static void cache_rehash(struct PdfCache *c) {
    free(c->buckets);
    c->nb = 64;
    while (c->nb < c->npages * 2) c->nb *= 2;
    c->buckets = xcalloc(c->nb, sizeof *c->buckets);
    for (size_t i = 0; i < c->npages; ++i) {
        size_t b = item_hash(c->pages[i].item) & (c->nb - 1);
        c->pages[i].next = c->buckets[b];
        c->buckets[b] = i + 1;
    }
}

/* The entry of a page whose item and fonts' numbers are those of `it`. An entry found through an item equal to `it` but not the same
 * one takes `it` instead (the same content): a page shipped again as an equal item (a page piece run again) is then found by the
 * pointer in the next file, not by comparing its operations again in every file. */
static PageEnt *cache_page(struct PdfCache *c, PdfItem *it, const int *font_num) {
    if (c->nb == 0) {
        return NULL;
    }
    for (size_t i = c->buckets[item_hash(it) & (c->nb - 1)]; i; i = c->pages[i - 1].next) {
        PageEnt *e = &c->pages[i - 1];
        if (e->item->hash != it->hash) {
            continue;
        }
        if (!pdf_item_equal(e->item, it)) {
            continue;
        }
        bool same = e->nf == it->nfonts;
        for (size_t k = 0; same && k < e->nf; ++k) {
            same = e->fid[k] == it->fonts[k] && e->fnum[k] == font_num[it->fonts[k]];
        }
        if (!same) {
            continue;
        }
        if (e->item != it) {
            PdfItem *old = e->item;
            e->item = pdf_item_retain(it);
            pdf_item_release(old);
        }
        return e;
    }
    return NULL;
}

static void cache_sweep(struct PdfCache *c) {
    size_t w = 0;
    for (size_t i = 0; i < c->npages; ++i) {
        PageEnt *e = &c->pages[i];
        if (e->used) {
            e->used = false;
            c->pages[w] = *e;
            w += 1;
        } else {
            pdf_item_release(e->item);
            free(e->fid);
            free(e->fnum);
            free(e->body);
            page_span_free(e);
            obj_block_free(&e->dests);
        }
    }
    c->npages = w;
    w = 0;
    for (size_t i = 0; i < c->nfonts; ++i) {
        FontEnt *e = &c->fonts[i];
        if (e->used) {
            e->used = false;
            c->fonts[w++] = *e;
        } else {
            free(e->tfm);
            free(e->body);
            free(e->names);
            free(e->attr);
        }
    }
    c->nfonts = w;
    w = 0;
    for (size_t i = 0; i < c->notfs; ++i) {
        OtfEnt *e = &c->otfs[i];
        if (e->used) {
            e->used = false;
            c->otfs[w] = *e;
            w += 1;
        } else {
            otf_ent_free(e);
        }
    }
    c->notfs = w;
    w = 0;
    for (size_t i = 0; i < c->ntus; ++i) {
        TuEnt *e = &c->tus[i];
        if (e->used) {
            e->used = false;
            c->tus[w++] = *e;
        } else {
            free(e->text);
            free(e->inputs);
            free(e->body);
        }
    }
    c->ntus = w;
    w = 0;
    for (size_t i = 0; i < c->nimgs; ++i) {
        ImgEnt *e = &c->imgs[i];
        if (e->used) {
            e->used = false;
            c->imgs[w++] = *e;
        } else {
            pdf_item_release(e->item);
            free(e->body);
            free(e->pdf_off);
        }
    }
    c->nimgs = w;
    cache_rehash(c);
}

static void cache_free(struct PdfCache *c) {
    if (!c) return;
    for (size_t i = 0; i < c->npages; ++i) {
        pdf_item_release(c->pages[i].item);
        free(c->pages[i].fid);
        free(c->pages[i].fnum);
        free(c->pages[i].body);
        page_span_free(&c->pages[i]);
        obj_block_free(&c->pages[i].dests);
    }
    for (size_t i = 0; i < c->nfonts; ++i) {
        free(c->fonts[i].tfm);
        free(c->fonts[i].body);
        free(c->fonts[i].names);
        free(c->fonts[i].attr);
    }
    for (size_t i = 0; i < c->notfs; ++i) {
        otf_ent_free(&c->otfs[i]);
    }
    free(c->otfs);
    for (size_t i = 0; i < c->ntus; ++i) {
        free(c->tus[i].text);
        free(c->tus[i].inputs);
        free(c->tus[i].body);
    }
    free(c->tu_table);
    for (size_t i = 0; i < c->nimgs; ++i) {
        pdf_item_release(c->imgs[i].item);
        free(c->imgs[i].body);
        free(c->imgs[i].pdf_off);
    }
    for (size_t i = 0; i < c->nmemo; ++i) {
        free(c->memo[i].plain);
        free(c->memo[i].packed);
    }
    free(c->memo);
    free(c->memo_buckets);
    obj_block_free(&c->outlines);
    for (size_t i = 0; i < c->noutline_items; ++i) {
        pdf_item_release(c->outline_items[i]);
    }
    free(c->outline_items);
    obj_block_free(&c->name_tree);
    strbuf_free(&c->spare_out);
    free(c->spare_x);
    free(c->spare_ins);
    id_region_free(&c->id_head);
    id_region_free(&c->id_tail);
    names_memo_free(&c->names);
    free(c->pages); free(c->fonts); free(c->tus); free(c->imgs); free(c->buckets); free(c);
}

/* ---- the cache across a repack (5.87) ----
 * A saved session keeps the pages, images, fonts and streams of the writer's cache, not the pages' spans and /ID leaves, their
 * destinations, the /ID's regions, the sorted names or the name tree (5.53, 5.77): a build after a load makes them again. A repack
 * loads its session in place of an equal state, so it takes those over from the cache it let go of. The loaded page entries are the
 * old ones, in the same order (w_pdf_cache writes them in order, pdf_cache_put_page appends): entry i of each holds the same item
 * (the session's copy of it), the same fonts and the same content stream, which are compared as well (the stream's bytes by
 * digest and length: the pairing is by construction, this only refuses a pairing that is not). A span is still used only when the
 * numbers it was written for are the file's (as for any span); the other blocks are keyed by their inputs in full, compared before
 * use. The outline entries hold their items: they are not taken over (made again in the first build). */
struct PdfCache *pdf_cache_take(TexState *s) {
    if (s->pdf == NULL || s->pdf->cache == NULL) {
        return NULL;
    }
    struct PdfCache *c = s->pdf->cache;
    s->pdf->cache = NULL;
    /* what is not taken over goes now, with the state, so that the loaded state is laid out where it was */
    for (size_t i = 0; i < c->npages; ++i) {
        pdf_item_release(c->pages[i].item);
        c->pages[i].item = NULL;
        free(c->pages[i].body);
        c->pages[i].body = NULL;        /* (its length and digest stay: they pair the entries) */
    }
    for (size_t i = 0; i < c->nimgs; ++i) {
        pdf_item_release(c->imgs[i].item);
        free(c->imgs[i].body);
        free(c->imgs[i].pdf_off);
    }
    c->nimgs = 0;
    for (size_t i = 0; i < c->nfonts; ++i) {
        free(c->fonts[i].tfm);
        free(c->fonts[i].body);
        free(c->fonts[i].names);
        free(c->fonts[i].attr);
    }
    c->nfonts = 0;
    for (size_t i = 0; i < c->notfs; ++i) {
        otf_ent_free(&c->otfs[i]);
    }
    c->notfs = 0;
    for (size_t i = 0; i < c->ntus; ++i) {
        free(c->tus[i].text);
        free(c->tus[i].inputs);
        free(c->tus[i].body);
    }
    c->ntus = 0;
    for (size_t i = 0; i < c->nmemo; ++i) {
        free(c->memo[i].plain);
        free(c->memo[i].packed);
    }
    c->nmemo = 0;
    obj_block_free(&c->outlines);
    for (size_t i = 0; i < c->noutline_items; ++i) {
        pdf_item_release(c->outline_items[i]);
    }
    c->noutline_items = 0;
    strbuf_free(&c->spare_out);
    return c;
}

static bool cache_pages_pair(const PageEnt *o, const PageEnt *n) {
    if (o->nf != n->nf || o->len != n->len || memcmp(o->digest, n->digest, sizeof o->digest) != 0) {
        return false;
    }
    for (size_t k = 0; k < o->nf; ++k) {
        if (o->fid[k] != n->fid[k] || o->fnum[k] != n->fnum[k]) {
            return false;
        }
    }
    return true;
}

/* A copy of `bytes` bytes at `p` in a new allocation; NULL for NULL. What a repack carries over is copied once the loaded state is laid
 * out (roadmap 5.88): left where the old state had it, each piece would hold a page of the old heap that is otherwise free. */
static void *carried_copy(const void *p, size_t bytes) {
    if (p == NULL) {
        return NULL;
    }
    void *q = xmalloc(bytes);
    if (bytes > 0) {
        memcpy(q, p, bytes);
    }
    return q;
}

static void obj_block_copy(ObjBlock *to, const ObjBlock *from) {
    *to = *from;
    to->key = carried_copy(from->key, from->key_length);
    to->bytes = carried_copy(from->bytes, from->length);
    to->objs = carried_copy(from->objs, from->nobjs * sizeof *from->objs);
}

void pdf_cache_carry_over(TexState *s, struct PdfCache *old) {
    if (old == NULL) {
        return;
    }
    if (s == NULL || s->pdf == NULL || s->pdf->cache == NULL) {
        cache_free(old);
        return;
    }
    struct PdfCache *c = s->pdf->cache;
    size_t n = c->npages;
    if (old->npages < n) {
        n = old->npages;
    }
    for (size_t i = 0; i < n; ++i) {
        PageEnt *o = &old->pages[i];
        PageEnt *e = &c->pages[i];
        if (!cache_pages_pair(o, e)) {
            continue;
        }
        page_span_free(e);
        obj_block_free(&e->dests);
        e->span_valid = o->span_valid;
        e->span_reserved = o->span_reserved;
        e->span = carried_copy(o->span, o->span_len);
        e->span_len = o->span_len;
        e->span_cobj = o->span_cobj;
        e->span_dobj = o->span_dobj;
        e->span_cont = o->span_cont;
        e->span_pages = o->span_pages;
        e->span_font_obj = carried_copy(o->span_font_obj, o->nf * sizeof *o->span_font_obj);
        e->span_objs = carried_copy(o->span_objs, o->span_nobjs * sizeof *o->span_objs);
        e->span_nobjs = o->span_nobjs;
        memcpy(e->span_digest, o->span_digest, sizeof e->span_digest);
        memcpy(e->leaf, o->leaf, sizeof e->leaf);
        e->leaf_valid = o->leaf_valid;
        obj_block_copy(&e->dests, &o->dests);
    }
    id_region_free(&c->id_head);
    id_region_free(&c->id_tail);
    id_region_copy(&c->id_head, &old->id_head);
    id_region_copy(&c->id_tail, &old->id_tail);
    names_memo_free(&c->names);
    c->names = old->names;
    c->names.keys = carried_copy(old->names.keys, old->names.keys_length);
    c->names.keys_cap = old->names.keys_length;
    c->names.order = carried_copy(old->names.order, old->names.count * sizeof *old->names.order);
    c->names.order_cap = old->names.count;
    obj_block_free(&c->name_tree);
    obj_block_copy(&c->name_tree, &old->name_tree);
    cache_free(old);                        /* (the originals: what held them goes back to the system, rec_heap_give_back) */
}

/* ---- the cache in a saved session (5.47) ----
 * A saved session keeps the writer's cache, so that the first build after a restart finds the pages, images and font blocks of the
 * last one. Its entries are read out and put back through these functions; what is put back is copied. An entry put back is found
 * only by the full identity the writer compares (the item's content, the numbers, the font's name and characters), as any other. */

_Static_assert(sizeof(((PdfCachedFont *)0)->tag) == T1_TAG_LENGTH + 1, "the tag of a cached font");

static struct PdfCache *cache_of(TexState *s) {
    struct PdfState *p = pdf_state(s);
    if (!p->cache) {
        p->cache = xcalloc(1, sizeof *p->cache);
    }
    return p->cache;
}

static uint8_t *bytes_copy(const uint8_t *bytes, size_t length) {
    uint8_t *copy = xmalloc(length + 1);
    if (length > 0) {
        memcpy(copy, bytes, length);
    }
    return copy;
}

size_t pdf_cached_pages(const TexState *s) {
    if (s->pdf == NULL || s->pdf->cache == NULL) {
        return 0;
    }
    return s->pdf->cache->npages;
}

void pdf_cached_page(const TexState *s, size_t i, PdfCachedPage *out) {
    const PageEnt *e = &s->pdf->cache->pages[i];
    out->item = e->item;
    out->fid = e->fid;
    out->fnum = e->fnum;
    out->nf = e->nf;
    out->body = e->body;
    out->len = e->len;
    memcpy(out->digest, e->digest, sizeof out->digest);
}

void pdf_cache_put_page(TexState *s, const PdfCachedPage *in) {
    struct PdfCache *c = cache_of(s);
    c->pages = xgrow(c->pages, &c->pcap, c->npages + 1, sizeof *c->pages, 16);
    PageEnt *e = &c->pages[c->npages];
    memset(e, 0, sizeof *e);
    e->item = pdf_item_retain(in->item);
    e->fid = xmalloc((in->nf + 1) * sizeof *e->fid);
    e->fnum = xmalloc((in->nf + 1) * sizeof *e->fnum);
    for (size_t k = 0; k < in->nf; ++k) {
        e->fid[k] = in->fid[k];
        e->fnum[k] = in->fnum[k];
    }
    e->nf = in->nf;
    e->body = bytes_copy(in->body, in->len);
    e->len = in->len;
    memcpy(e->digest, in->digest, sizeof e->digest);
    c->npages += 1;
    if (c->npages * 2 > c->nb) {
        cache_rehash(c);
    } else {
        size_t b = item_hash(e->item) & (c->nb - 1);
        e->next = c->buckets[b];
        c->buckets[b] = c->npages;
    }
}

size_t pdf_cached_images(const TexState *s) {
    if (s->pdf == NULL || s->pdf->cache == NULL) {
        return 0;
    }
    return s->pdf->cache->nimgs;
}

void pdf_cached_image(const TexState *s, size_t i, PdfCachedImage *out) {
    const ImgEnt *e = &s->pdf->cache->imgs[i];
    out->item = e->item;
    out->level = e->level;
    out->num = e->num;
    out->num2 = e->num2;
    out->count0 = e->count0;
    out->body = e->body;
    out->len = e->len;
    memcpy(out->digest, e->digest, sizeof out->digest);
    out->nobj = e->nobj;
    out->objnum[0] = e->objnum[0];
    out->objnum[1] = e->objnum[1];
    out->pdf_off = e->pdf_off;
    out->off[0] = e->off[0];
    out->off[1] = e->off[1];
}

bool pdf_cache_put_image(TexState *s, const PdfCachedImage *in) {
    /* (write_image reads nobj offsets from pdf_off when there is one, else from the two-element arrays) */
    if (in->pdf_off != NULL) {
        if (in->count0 < 0 || (uint64_t)in->count0 + 1 != (uint64_t)in->nobj) {
            return false;
        }
    } else if (in->nobj > 2) {
        return false;
    }
    struct PdfCache *c = cache_of(s);
    c->imgs = xgrow(c->imgs, &c->imgcap, c->nimgs + 1, sizeof *c->imgs, 8);
    ImgEnt *e = &c->imgs[c->nimgs];
    memset(e, 0, sizeof *e);
    e->item = pdf_item_retain(in->item);
    e->level = in->level;
    e->num = in->num;
    e->num2 = in->num2;
    e->count0 = in->count0;
    e->body = bytes_copy(in->body, in->len);
    e->len = in->len;
    memcpy(e->digest, in->digest, sizeof e->digest);
    e->nobj = in->nobj;
    e->objnum[0] = in->objnum[0];
    e->objnum[1] = in->objnum[1];
    if (in->pdf_off != NULL) {
        e->pdf_off = xmalloc((in->nobj + 1) * sizeof *e->pdf_off);
        for (size_t k = 0; k < in->nobj; ++k) {
            e->pdf_off[k] = in->pdf_off[k];
        }
    }
    e->off[0] = in->off[0];
    e->off[1] = in->off[1];
    c->nimgs += 1;
    return true;
}

size_t pdf_cached_fonts(const TexState *s) {
    if (s->pdf == NULL || s->pdf->cache == NULL) {
        return 0;
    }
    return s->pdf->cache->nfonts;
}

void pdf_cached_font(const TexState *s, size_t i, PdfCachedFont *out) {
    const FontEnt *e = &s->pdf->cache->fonts[i];
    out->tfm = e->tfm;
    out->level = e->level;
    out->tfont = e->tfont;
    out->obj = e->obj;
    out->desc_obj = e->desc_obj;
    out->tu_obj = e->tu_obj;
    out->owner = e->owner;
    out->subset = e->subset;
    out->all_glyphs = e->all_glyphs;
    memcpy(out->tag, e->tag, sizeof out->tag);
    memcpy(out->chars, e->chars, sizeof out->chars);
    memcpy(out->enc_chars, e->enc_chars, sizeof out->enc_chars);
    out->names = e->names;
    out->names_length = e->names_length;
    out->attr = e->attr;
    out->attr_length = e->attr_length;
    out->body = e->body;
    out->len = e->len;
    memcpy(out->digest, e->digest, sizeof out->digest);
    out->offs[0] = e->offs[0];
    out->offs[1] = e->offs[1];
    out->offs[2] = e->offs[2];
}

bool pdf_cache_put_font(TexState *s, const PdfCachedFont *in) {
    /* (the offsets only go into the cross-reference table; the tag is compared as a string) */
    if (memchr(in->tag, 0, sizeof in->tag) == NULL) {
        return false;
    }
    struct PdfCache *c = cache_of(s);
    c->fonts = xgrow(c->fonts, &c->fcap, c->nfonts + 1, sizeof *c->fonts, 8);
    FontEnt *e = &c->fonts[c->nfonts];
    memset(e, 0, sizeof *e);
    e->tfm = xstrdup(in->tfm);
    e->level = in->level;
    e->tfont = in->tfont;
    e->obj = in->obj;
    e->desc_obj = in->desc_obj;
    e->tu_obj = in->tu_obj;
    e->owner = in->owner;
    e->subset = in->subset;
    e->all_glyphs = in->all_glyphs;
    memcpy(e->tag, in->tag, sizeof e->tag);
    memcpy(e->chars, in->chars, sizeof e->chars);
    memcpy(e->enc_chars, in->enc_chars, sizeof e->enc_chars);
    if (in->owner) {
        e->names = bytes_copy(in->names, in->names_length);
        e->names_length = in->names_length;
    }
    if (in->attr_length > 0) {
        e->attr = bytes_copy(in->attr, in->attr_length);
        e->attr_length = in->attr_length;
    }
    e->body = bytes_copy(in->body, in->len);
    e->len = in->len;
    memcpy(e->digest, in->digest, sizeof e->digest);
    e->offs[0] = in->offs[0];
    e->offs[1] = in->offs[1];
    e->offs[2] = in->offs[2];
    c->nfonts += 1;
    return true;
}

static void asm_free(Pdf *w) {
    strbuf_free(&w->out);
    free(w->x);
    free(w->ins);
    free(w->leaves);
    for (size_t i = 0; i < w->nretired; ++i) {
        free(w->retired[i]);
    }
    free(w->retired);
    memset(w, 0, sizeof *w);
}

/* ---- annotations, destinations, outlines, objects, the catalog (M11) ---- */

/* /Rect [llx lly urx ury] of an annotation op, in bp, the margin added on every side */
static void put_rect(Pdf *w, const PdfItem *it, const POp *op) {
    num_digits = it->digits < 0 ? 0 : it->digits > 5 ? 5 : it->digits;
    double H = it->height;
    double m = op->m;
    double llx = (it->h_origin + (double)op->x - m) * BP_PER_SP;
    double urx = (it->h_origin + (double)op->x + op->w + m) * BP_PER_SP;
    double lly = (H - (it->v_origin + (double)op->y + op->d + m)) * BP_PER_SP;
    double ury = (H - (it->v_origin + (double)op->y - op->h - m)) * BP_PER_SP;
    put(&w->out, "/Rect [");
    put_num(&w->out, llx); put(&w->out, " "); put_num(&w->out, lly); put(&w->out, " ");
    put_num(&w->out, urx); put(&w->out, " "); put_num(&w->out, ury);
    put(&w->out, "]\n");
}

/* The XObjects a page or form refers to: /XObject << /Fm17 17 0 R /Im18 18 0 R >> */
/* The /ProcSet of a page or form, as pdfTeX's "Generate ProcSet": /Text when it uses a font, and /ImageB, /ImageC and /ImageI by the
 * images it shows itself (not those of its forms). */
static void write_procset(StrBuf *out, PdfItem *it, bool text) {
    int images = 0;
    item_ref_ops(it);
    for (size_t q = 0; q < it->nref_ops; ++q) {
        const POp *op = PDF_OP(it, it->ref_ops[q]);
        if (op->kind == PO_REFXIMAGE) {
            images |= op->code & (IMAGE_PROCSET_B | IMAGE_PROCSET_C | IMAGE_PROCSET_I);
        }
    }
    put(out, "/ProcSet [/PDF");
    if (text) {
        put(out, " /Text");
    }
    if (images & IMAGE_PROCSET_B) {
        put(out, " /ImageB");
    }
    if (images & IMAGE_PROCSET_C) {
        put(out, " /ImageC");
    }
    if (images & IMAGE_PROCSET_I) {
        put(out, " /ImageI");
    }
    put(out, "]\n");
}

static void write_xobject_resources(StrBuf *out, PdfItem *it) {
    bool open = false;
    item_ref_ops(it);
    for (size_t q = 0; q < it->nref_ops; ++q) {
        const POp *op = PDF_OP(it, it->ref_ops[q]);
        if (op->kind != PO_REFXFORM && op->kind != PO_REFXIMAGE) continue;
        bool seen = false;
        for (size_t j = 0; j < q && !seen; ++j) {
            const POp *before = PDF_OP(it, it->ref_ops[j]);
            seen = before->kind == op->kind && before->font == op->font;
        }
        if (seen) continue;
        if (!open) { put(out, "/XObject <<"); open = true; }
        strbuf_printf(out, " /%s%d %d 0 R", op->kind == PO_REFXFORM ? "Fm" : "Im", op->font, op->font);
    }
    if (open) put(out, " >>\n");
}

/* The graphics states of the alphas of the native fonts with color=RRGGBBAA (AA below FF) that a page or form uses (text_group_begin) */
static void write_alpha_resources(const TexState *s, StrBuf *out, const PdfItem *it) {
    bool used[256];
    memset(used, 0, sizeof used);
    bool any = false;
    for (size_t k = 0; k < it->nfonts; ++k) {
        const Font *f = font_of(s, font_root(s, it->fonts[k]));
        if (f->ot == NULL) {
            continue;
        }
        uint32_t rgba = 0;
        if (!otfont_colored(f->ot, &rgba)) {
            continue;
        }
        uint32_t alpha = rgba & 0xFF;
        if (alpha == 0xFF) {
            continue;
        }
        used[alpha] = true;
        any = true;
    }
    if (!any) {
        return;
    }
    put(out, "/ExtGState <<");
    for (uint32_t alpha = 0; alpha < 256; ++alpha) {
        if (!used[alpha]) {
            continue;
        }
        put(out, " ");
        put_alpha_name(out, alpha);
        put(out, " << /ca ");
        put_fraction(out, (double)alpha / 255.0, 8);
        put(out, " /CA ");
        put_fraction(out, (double)alpha / 255.0, 8);
        put(out, " >>");
    }
    put(out, " >>\n");
}

/* A destination's array after "[N 0 R ": it depends on the page and the operation alone (num_digits is the page's when called). */
static void put_dest_tail(StrBuf *b, const PdfItem *it, const POp *op) {
    double H = it->height;
    double X = (it->h_origin + (double)op->x) * BP_PER_SP;
    double Y = (H - (it->v_origin + (double)op->y)) * BP_PER_SP;
    switch (op->mode) {
    case 0:
        put(b, "/XYZ ");
        put_num(b, X);
        put(b, " ");
        put_num(b, Y);
        put(b, " ");
        if (op->m == (int32_t)NULL_FLAG) {
            put(b, "null");
        } else {
            /* pdfTeX prints the zoom's thousands, a dot and the rest as two integers: zoom 1050 is "1.50" */
            strbuf_printf(b, "%d.%d", (int)(op->m / 1000), (int)(op->m % 1000));
        }
        break;
    case 1:
        put(b, "/Fit");
        break;
    case 2:
        put(b, "/FitH ");
        put_num(b, Y);
        break;
    case 3:
        put(b, "/FitV ");
        put_num(b, X);
        break;
    case 4:
        put(b, "/FitB");
        break;
    case 5:
        put(b, "/FitBH ");
        put_num(b, Y);
        break;
    case 6:
        put(b, "/FitBV ");
        put_num(b, X);
        break;
    default:
        /* (/FitR: the rectangle of the destination's box) */
        put(b, "/FitR ");
        put_num(b, X);
        put(b, " ");
        put_num(b, (H - (it->v_origin + (double)op->y + op->d)) * BP_PER_SP);
        put(b, " ");
        put_num(b, (it->h_origin + (double)op->x + op->w) * BP_PER_SP);
        put(b, " ");
        put_num(b, (H - (it->v_origin + (double)op->y - op->h)) * BP_PER_SP);
        break;
    }
    put(b, "]");
}

static uint64_t name_hash(const uint8_t *key, size_t len);

/* The destinations and link names of a page (derived data of the item, made once: see PdfItem). */
static const struct PdfItemNames *item_names(PdfItem *it) {
    if (it->names_of == it->nops + 1) {
        return it->names;
    }
    item_names_free(it->names);
    it->names = NULL;
    item_ref_ops(it);
    struct PdfItemNames *n = xcalloc(1, sizeof *n);
    size_t ndests = 0;
    size_t nlinks = 0;
    for (size_t q = 0; q < it->nref_ops; ++q) {
        const POp *op = PDF_OP(it, it->ref_ops[q]);
        if (op->kind == PO_DEST) {
            ndests += 1;
        } else if (op->kind == PO_ANNOT && op->mode != 0) {
            nlinks += 1;
        }
    }
    n->dests = xmalloc((ndests + 1) * sizeof *n->dests);
    n->links = xmalloc((nlinks + 1) * sizeof *n->links);
    StrBuf arrays = {0};
    StrBuf keys = {0};
    int saved_digits = num_digits;
    num_digits = it->digits;
    if (num_digits < 0) {
        num_digits = 0;
    }
    if (num_digits > 5) {
        num_digits = 5;
    }
    for (size_t q = 0; q < it->nref_ops; ++q) {
        uint32_t at = it->ref_ops[q];
        const POp *op = PDF_OP(it, at);
        if (op->kind == PO_DEST) {
            ItemName *d = &n->dests[n->ndests];
            memset(d, 0, sizeof *d);
            d->op = at;
            d->key_off = (uint32_t)keys.length;
            if (it->text != NULL) {
                d->klen = op->len;
                strbuf_append_bytes(&keys, it->text + op->off, op->len);
                d->hash = name_hash(it->text + op->off, op->len);
            } else {
                d->klen = 0;
                d->null_key = true;
                d->hash = name_hash(NULL, 0);
            }
            d->array_off = (uint32_t)arrays.length;
            put_dest_tail(&arrays, it, op);
            d->array_len = (uint32_t)(arrays.length - d->array_off);
            n->ndests += 1;
            continue;
        }
        if (op->kind != PO_ANNOT || op->mode == 0) {
            continue;
        }
        /* name SOH attr NUL action */
        if (it->text == NULL) {
            n->bad_link = true;
            continue;
        }
        const uint8_t *txt = it->text + op->off;
        const uint8_t *soh = memchr(txt, 1, op->len);
        if (soh == NULL) {
            n->bad_link = true;
            continue;
        }
        if (soh == txt) {
            continue;                       /* (a link without a name: to a page or an action) */
        }
        uint32_t klen = (uint32_t)(soh - txt);
        uint64_t hash = name_hash(txt, klen);
        bool seen = false;
        size_t scan = n->nlinks;
        if (scan > LINK_NAMES_DISTINCT) {
            scan = LINK_NAMES_DISTINCT;
        }
        for (size_t k = 0; k < scan && !seen; ++k) {
            const ItemName *o = &n->links[k];
            seen = o->hash == hash && o->klen == klen && memcmp(keys.data + o->key_off, txt, klen) == 0;
        }
        if (seen) {
            continue;
        }
        ItemName *l = &n->links[n->nlinks];
        memset(l, 0, sizeof *l);
        l->op = at;
        l->key_off = (uint32_t)keys.length;
        l->klen = klen;
        l->hash = hash;
        strbuf_append_bytes(&keys, txt, klen);
        n->nlinks += 1;
    }
    num_digits = saved_digits;
    n->arrays = arrays.data;
    n->keys = keys.data;
    it->names = n;
    it->names_of = it->nops + 1;
    return n;
}

/* The name of a destination or link of item `it`, or NULL when the item has no text (an empty name). */
static const uint8_t *item_name_key(const struct PdfItemNames *names, const ItemName *n) {
    if (n->null_key) {
        return NULL;
    }
    if (n->klen == 0) {
        return (const uint8_t *)"";
    }
    return names->keys + n->key_off;
}

/* "[N 0 R " and the destination's array. */
static void put_dest_array(Pdf *w, const struct PdfItemNames *names, const ItemName *d, size_t page_obj) {
    strbuf_append_bytes(&w->out, (const uint8_t *)"[", 1);
    put_ref(&w->out, page_obj);
    strbuf_append_bytes(&w->out, (const uint8_t *)" ", 1);
    strbuf_append_bytes(&w->out, names->arrays + d->array_off, d->array_len);
}

/* A page with destinations or links that name one: its number in the file, its item and their list */
typedef struct {
    size_t page;
    PdfItem *item;
    const struct PdfItemNames *names;
    PageEnt *entry;                         /* its cache entry, which keeps its destinations as a block */
} NamedPage;

typedef struct { const uint8_t *key; size_t klen; size_t obj; uint64_t hash; } NameEnt;
static int name_cmp(const void *a, const void *b) {
    const NameEnt *x = a, *y = b;
    size_t n = x->klen < y->klen ? x->klen : y->klen;
    int c = n ? memcmp(x->key, y->key, n) : 0;
    if (c) return c;
    return x->klen < y->klen ? -1 : x->klen > y->klen;
}

/* Whether the names are the memo's, in the same order (lengths and bytes compared in full). */
static bool names_memo_same(const NamesMemo *m, const NameEnt *names, size_t count) {
    if (!m->valid || m->count != count) {
        return false;
    }
    size_t at = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t length = 0;
        if (at + sizeof length > m->keys_length) {
            return false;
        }
        memcpy(&length, m->keys + at, sizeof length);
        at += sizeof length;
        if (length != names[i].klen || at + length > m->keys_length) {
            return false;
        }
        if (length > 0 && memcmp(m->keys + at, names[i].key, length) != 0) {
            return false;
        }
        at += length;
    }
    return at == m->keys_length;
}

static void names_memo_keep(NamesMemo *m, const NameEnt *names, size_t count, const size_t *order) {
    m->keys_length = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t length = names[i].klen;
        size_t need = m->keys_length + sizeof length + length;
        if (need > m->keys_cap) {
            size_t cap = m->keys_cap;
            if (cap == 0) {
                cap = 1024;
            }
            while (cap < need) {
                cap = cap * 2;
            }
            m->keys = xrealloc(m->keys, cap);
            m->keys_cap = cap;
        }
        memcpy(m->keys + m->keys_length, &length, sizeof length);
        m->keys_length += sizeof length;
        if (length > 0) {
            memcpy(m->keys + m->keys_length, names[i].key, length);
        }
        m->keys_length += length;
    }
    if (count > m->order_cap) {
        m->order = xrealloc(m->order, count * sizeof *m->order);
        m->order_cap = count;
    }
    if (count > 0) {
        memcpy(m->order, order, count * sizeof *order);
    }
    m->count = count;
    m->valid = true;
}

typedef struct {
    NameEnt name;
    size_t found;                   /* its position in the order found */
} NameSorted;

static int name_sorted_cmp(const void *a, const void *b) {
    const NameSorted *x = a;
    const NameSorted *y = b;
    return name_cmp(&x->name, &y->name);
}

/* Puts the destination names (distinct) in the order of the name tree. A file whose names are the last file's, in the same order,
 * takes the order the last file found (names_memo_same); the others are sorted and kept for the next file. */
static void names_sort(NamesMemo *m, NameEnt *names, size_t count) {
    NameEnt *found = xmalloc((count + 1) * sizeof *found);
    if (count > 0) {
        memcpy(found, names, count * sizeof *names);
    }
    if (names_memo_same(m, found, count)) {
        for (size_t i = 0; i < count; ++i) {
            names[i] = found[m->order[i]];
        }
        free(found);
        return;
    }
    NameSorted *sorted = xmalloc((count + 1) * sizeof *sorted);
    for (size_t i = 0; i < count; ++i) {
        sorted[i].name = found[i];
        sorted[i].found = i;
    }
    qsort(sorted, count, sizeof *sorted, name_sorted_cmp);
    size_t *order = xmalloc((count + 1) * sizeof *order);
    for (size_t i = 0; i < count; ++i) {
        names[i] = sorted[i].name;
        order[i] = sorted[i].found;
    }
    names_memo_keep(m, found, count, order);
    free(order);
    free(sorted);
    free(found);
}

const char *pdf_ximage_label(TexState *s, long n, size_t *len, size_t *file_len) {
    struct PdfState *p = s->pdf;
    if (!p) return NULL;
    for (size_t i = p->count; i-- > 0;) {
        const PdfItem *it = p->items[i];
        if (it->kind == PI_XIMAGE && it->num == n) {
            *len = it->lab_len;
            *file_len = it->lab_len;
            if (it->count[5] >= 0 && (size_t)it->count[5] < it->lab_len) {
                *file_len = (size_t)it->count[5];
            }
            return (const char *)it->text + it->lab_off;
        }
    }
    return NULL;
}

/* The text of the object \\pdfobj made under number n (for \\showbox), or NULL. */
const char *pdf_obj_text(TexState *s, long n, size_t *len) {
    struct PdfState *p = s->pdf;
    if (!p) return NULL;
    for (size_t i = p->count; i-- > 0;) {
        const PdfItem *it = p->items[i];
        if (it->kind == PI_OBJ && it->num == n) { *len = it->res_len; return (const char *)it->text + it->res_off; }
    }
    return NULL;
}

/* The named destinations that were referred to and never made, each once, in the order pdfTeX reports them (from the last first
 * mention down): appended to *out, each as its length in four bytes (least significant first) and its bytes. The list is a function of
 * the shipped items alone; the replay of the final unit compares it (record.c, rec_note_dest_report). */
void pdf_missing_dest_names(TexState *s, StrBuf *out) {
    struct PdfState *p = s->pdf;
    if (!p) return;
    typedef struct { const uint8_t *k; size_t n; uint64_t hash; } K;
    K *defined = NULL, *wanted = NULL;
    size_t nd = 0, nw = 0, cd = 0, cw = 0;
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE) {
            continue;
        }
        /* (destinations and annotations: a page's characters are not looked at; the names and their hashes are the item's) */
        const struct PdfItemNames *names = item_names(it);
        for (size_t r = 0; r < names->ndests; ++r) {
            const ItemName *d = &names->dests[r];
            if (PDF_OP(it, d->op)->code) {
                continue;
            }
            if (nd == cd) {
                if (cd == 0) {
                    cd = 16;
                }
                while (cd < nd + names->ndests) {
                    cd = cd * 2;
                }
                defined = xrealloc(defined, cd * sizeof *defined);
            }
            defined[nd].k = item_name_key(names, d);
            defined[nd].n = d->klen;
            defined[nd].hash = d->hash;
            nd += 1;
        }
        for (size_t r = 0; r < names->nlinks; ++r) {
            const ItemName *l = &names->links[r];
            if (nw == cw) {
                if (cw == 0) {
                    cw = 16;
                }
                while (cw < nw + names->nlinks) {
                    cw = cw * 2;
                }
                wanted = xrealloc(wanted, cw * sizeof *wanted);
            }
            wanted[nw].k = item_name_key(names, l);
            wanted[nw].n = l->klen;
            wanted[nw].hash = l->hash;
            nw += 1;
        }
    }
    /* (the outlines name their destinations after the pages: pdfTeX writes them at the end of the job) */
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind == PI_OUTLINE && (it->flags & 1)) {
            const uint8_t *act = it->text + it->res_off, *soh = memchr(act, 1, it->res_len);
            if (soh > act) {
                wanted = xgrow(wanted, &cw, nw + 1, sizeof *wanted, 16);
                wanted[nw].k = act;
                wanted[nw].n = (size_t)(soh - act);
                wanted[nw].hash = name_hash(act, wanted[nw].n);
                nw += 1;
            }
        }
    }
    /* the ones missing, each once, in the order of their first mention; pdfTeX gives a name an object number when it is first
     * mentioned and reports the objects that were never made from the last one down */
    /* a table of the names seen (made, or reported already): open addressing on a hash of the bytes, which only finds the slot;
     * a name is seen when the bytes are equal */
    size_t slots = 16;
    while (slots < 2 * (nd + nw)) {
        slots *= 2;
    }
    K *table = xcalloc(slots, sizeof *table);
    K *miss = NULL;
    size_t nm = 0;
    for (size_t pass = 0; pass < 2; ++pass) {
        size_t count = nd;
        if (pass == 1) {
            count = nw;
        }
        for (size_t i = 0; i < count; ++i) {
            K name;
            if (pass == 0) {
                name = defined[i];
            } else {
                name = wanted[i];
            }
            if (name.k == NULL) {
                continue;                       /* (an empty name in an item without text: no link names it, every one is longer) */
            }
            size_t at = (size_t)(name.hash & (slots - 1));
            bool seen = false;
            while (table[at].k != NULL) {
                if (table[at].n == name.n && memcmp(table[at].k, name.k, name.n) == 0) {
                    seen = true;
                    break;
                }
                at = (at + 1) & (slots - 1);
            }
            if (seen) {
                continue;
            }
            table[at] = name;
            if (pass == 1) {
                miss = xrealloc(miss, (nm + 1) * sizeof *miss);
                miss[nm] = name;
                nm += 1;
            }
        }
    }
    free(table);
    for (size_t i = nm; i-- > 0;) {
        size_t n = miss[i].n;
        for (int byte = 0; byte < 4; ++byte) {
            strbuf_append(out, (uint8_t)((n >> (8 * byte)) & 0xff));
        }
        for (size_t k = 0; k < n; ++k) {
            strbuf_append(out, miss[i].k[k]);
        }
    }
    free(defined);
    free(wanted);
    free(miss);
}


/* ---- the stream memo (roadmap 5.50) ----
 * Forms, stream objects and images are written again in every file, and a form is not an object the writer can keep whole: its
 * dictionary names the object numbers of the fonts and resources, which another file may number differently. What is kept is the
 * work that costs: the deflated bytes of a stream, found again by the plain bytes and the level alone (the deflated bytes depend on
 * nothing else in one engine: its zlib and the chunking of deflate_chunk are fixed, and a saved session made with another deflate is
 * not used, pdf_stream_memo_encoder being part of its identity). A stream is found only when its plain bytes are equal, compared in full; the hash
 * only chooses the bucket. Pages, fonts and CMaps have their own caches, by the identity that makes the whole object.
 *
 * The memo is the writer's (one per TexState, freed with its cache, kept in a saved session) and bounded: MEMO_ENTRIES_MAX entries
 * and memo_budget bytes (plain and deflated). A stream larger than a quarter of the budget is not kept. To keep a new stream when
 * full, the entry used longest ago is evicted, never one the file being written has used: with more streams than the budget holds,
 * the ones kept first stay and are found in every file, where evicting in turn would find none. */
enum { MEMO_ENTRIES_MAX = 8192, MEMO_ENTRY_OVERHEAD = 64 };
#define MEMO_BUDGET_DEFAULT ((size_t)32 << 20)
#define MEMO_BUDGET_MAX ((size_t)1 << 30)     /* (so that an entry, a quarter at most, fits the counts a saved session allows) */

/* The budget: MEMO_BUDGET_DEFAULT, or NUTEX_STREAM_MEMO_BYTES (a test aid: a number of bytes, at most MEMO_BUDGET_MAX). */
static size_t memo_budget(struct PdfCache *c) {
    if (c->memo_budget_known) {
        return c->memo_budget;
    }
    c->memo_budget_known = true;
    c->memo_budget = MEMO_BUDGET_DEFAULT;
    const char *e = getenv("NUTEX_STREAM_MEMO_BYTES");
    if (e == NULL) {
        return c->memo_budget;
    }
    size_t value = 0;
    bool ok = e[0] != 0;
    for (const char *q = e; *q != 0 && ok; ++q) {
        if (*q < '0' || *q > '9') {
            ok = false;
            break;
        }
        value = value * 10 + (size_t)(*q - '0');
        if (value > MEMO_BUDGET_MAX) {
            ok = false;
        }
    }
    if (!ok) {
        fprintf(stderr, "NuTeX: NUTEX_STREAM_MEMO_BYTES is not a number of bytes up to %zu; the default budget is used\n",
                (size_t)MEMO_BUDGET_MAX);
        return c->memo_budget;
    }
    c->memo_budget = value;
    return c->memo_budget;
}

static size_t memo_entry_bytes(size_t plain_length, size_t packed_length) {
    return plain_length + packed_length + MEMO_ENTRY_OVERHEAD;
}

static uint64_t memo_hash(const uint8_t *data, size_t n) {
    uint64_t h = hash_mix(0x6A09E667F3BCC908ull, &n, sizeof n);
    return hash_mix(h, data, n);
}

static void memo_rehash(struct PdfCache *c) {
    size_t nb = 64;
    while (nb < 2 * c->nmemo) {
        nb *= 2;
    }
    if (nb != c->memo_nb) {
        free(c->memo_buckets);
        c->memo_buckets = xmalloc(nb * sizeof *c->memo_buckets);
        c->memo_nb = nb;
    }
    memset(c->memo_buckets, 0, nb * sizeof *c->memo_buckets);
    for (size_t i = 0; i < c->nmemo; ++i) {
        size_t b = c->memo[i].hash & (nb - 1);
        c->memo[i].next = c->memo_buckets[b];
        c->memo_buckets[b] = i + 1;
    }
}

/* Puts the last entry into its bucket (making the buckets again when they are too few). */
static void memo_link_last(struct PdfCache *c) {
    if (c->nmemo * 2 > c->memo_nb) {
        memo_rehash(c);
        return;
    }
    MemoEnt *e = &c->memo[c->nmemo - 1];
    size_t b = e->hash & (c->memo_nb - 1);
    e->next = c->memo_buckets[b];
    c->memo_buckets[b] = c->nmemo;
}

/* The entry of the memo that holds data[0, n) deflated at `level`, or -1. NUTEX_FAULT=streamlength takes an entry of the same
 * length for it, and streamlevel one of another level (faults for the tests: the comparison of warm and cold output notices them). */
static long memo_find(const struct PdfCache *c, const uint8_t *data, size_t n, int level, uint64_t hash) {
    bool length_only = pdf_fault("streamlength");
    bool any_level = pdf_fault("streamlevel");
    if (length_only) {
        for (size_t i = 0; i < c->nmemo; ++i) {
            const MemoEnt *e = &c->memo[i];
            if (e->plain_length == n && (e->level == level || any_level)) {
                return (long)i;
            }
        }
        return -1;
    }
    if (c->memo_nb == 0) {
        return -1;
    }
    for (size_t k = c->memo_buckets[hash & (c->memo_nb - 1)]; k != 0; k = c->memo[k - 1].next) {
        const MemoEnt *e = &c->memo[k - 1];
        if (e->hash != hash || e->plain_length != n) {
            continue;
        }
        if (e->level != level && !any_level) {
            continue;
        }
        if (n > 0 && memcmp(e->plain, data, n) != 0) {
            continue;
        }
        return (long)(k - 1);
    }
    return -1;
}

/* Removes entry i (the last entry takes its place; the buckets are made again by the caller). */
static void memo_remove(struct PdfCache *c, size_t i) {
    MemoEnt *e = &c->memo[i];
    c->memo_bytes -= memo_entry_bytes(e->plain_length, e->packed_length);
    free(e->plain);
    free(e->packed);
    c->nmemo -= 1;
    if (i != c->nmemo) {
        c->memo[i] = c->memo[c->nmemo];
    }
}

/* Whether the deflated bytes of an entry put back from a saved session inflate to its plain bytes (checked once, at the entry's
 * first use: a saved session is input from outside, and its checksum only finds damage). */
static bool memo_verified(MemoEnt *e) {
    if (!e->unverified) {
        return true;
    }
    uint8_t *out = xmalloc(e->plain_length + 1);
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit(&z) != Z_OK) {
        free(out);
        return false;
    }
    bool ok = true;
    size_t in_done = 0;
    size_t out_done = 0;
    int status = Z_OK;
    /* (in steps of at most 1 GB: zlib counts in uInt) */
    while (status == Z_OK) {
        size_t in_step = e->packed_length - in_done;
        if (in_step > ((size_t)1 << 30)) {
            in_step = (size_t)1 << 30;
        }
        size_t out_step = e->plain_length + 1 - out_done;
        if (out_step > ((size_t)1 << 30)) {
            out_step = (size_t)1 << 30;
        }
        z.next_in = e->packed + in_done;
        z.avail_in = (uInt)in_step;
        z.next_out = out + out_done;
        z.avail_out = (uInt)out_step;
        status = inflate(&z, Z_NO_FLUSH);
        in_done += in_step - z.avail_in;
        out_done += out_step - z.avail_out;
        if (status == Z_OK && in_step == z.avail_in && out_step == z.avail_out) {
            break;                                  /* (no progress: the input ended before the stream did) */
        }
    }
    if (status != Z_STREAM_END || in_done != e->packed_length || out_done != e->plain_length) {
        ok = false;
    } else if (e->plain_length > 0 && memcmp(out, e->plain, e->plain_length) != 0) {
        ok = false;
    }
    inflateEnd(&z);
    free(out);
    if (ok) {
        e->unverified = false;
    }
    return ok;
}

/* Keeps data[0, n) deflated at `level` as `packed` (the memo takes the buffer when it returns true). False when the stream is too
 * large for the budget, or there is no room without evicting an entry this file has used. */
static bool memo_admit(struct PdfCache *c, PdfStreamKind kind, const uint8_t *data, size_t n, int level, uint64_t hash,
                       uint8_t *packed, size_t packed_length) {
    size_t budget = memo_budget(c);
    size_t need = memo_entry_bytes(n, packed_length);
    if (need > budget / 4) {
        c->memo_refused += 1;
        return false;
    }
    bool evicted = false;
    while (c->memo_bytes + need > budget || c->nmemo >= MEMO_ENTRIES_MAX) {
        long victim = -1;
        for (size_t i = 0; i < c->nmemo; ++i) {
            if (c->memo[i].last_use >= c->memo_clock) {
                continue;
            }
            if (victim < 0 || c->memo[i].last_use < c->memo[victim].last_use) {
                victim = (long)i;
            }
        }
        if (victim < 0) {
            if (evicted) {
                memo_rehash(c);
            }
            c->memo_refused += 1;
            return false;
        }
        memo_remove(c, (size_t)victim);
        c->memo_evicted += 1;
        evicted = true;
    }
    c->memo = xgrow(c->memo, &c->memocap, c->nmemo + 1, sizeof *c->memo, 16);
    MemoEnt *e = &c->memo[c->nmemo];
    memset(e, 0, sizeof *e);
    e->plain = bytes_copy(data, n);
    e->plain_length = n;
    e->packed = packed;
    e->packed_length = packed_length;
    e->level = level;
    e->kind = kind;
    e->hash = hash;
    e->last_use = c->memo_clock;
    c->nmemo += 1;
    c->memo_bytes += need;
    if (evicted) {
        memo_rehash(c);
    } else {
        memo_link_last(c);
    }
    return true;
}

/* A stream of a file: its kind, data and level; then (stream_batch) the bytes to write: deflated (`packed`, NULL when it is written
 * as it is), owned by the memo or by the request (`owned`, freed by stream_req_free). */
typedef struct {
    PdfStreamKind kind;
    const uint8_t *data;
    size_t length;
    int level;
    const uint8_t *packed;
    size_t packed_length;
    uint8_t *owned;
} StreamReq;

static void stream_req_free(StreamReq *r) {
    free(r->owned);
    r->owned = NULL;
    r->packed = NULL;
}

/* Finds the deflated bytes of each stream in the memo, deflates the others (on several threads, run_stream_jobs) and keeps them.
 * The bytes are those deflate_chunk and deflate_join make, whether found or made. */
static void stream_batch(struct PdfCache *c, PdfStats *st, StreamReq *reqs, size_t count) {
    StreamJob *jobs = xcalloc(count + 1, sizeof *jobs);
    size_t *job_req = xcalloc(count + 1, sizeof *job_req);
    uint64_t *hashes = xcalloc(count + 1, sizeof *hashes);
    size_t njobs = 0;
    for (size_t i = 0; i < count; ++i) {
        StreamReq *r = &reqs[i];
        r->packed = NULL;
        r->packed_length = 0;
        r->owned = NULL;
        if (r->level <= 0) {
            continue;
        }
        if (r->level > 9) {
            r->level = 9;
        }
        hashes[i] = memo_hash(r->data, r->length);
        long hit = memo_find(c, r->data, r->length, r->level, hashes[i]);
        if (hit >= 0 && !memo_verified(&c->memo[hit])) {
            memo_remove(c, (size_t)hit);
            memo_rehash(c);
            hit = -1;
        }
        if (hit >= 0) {
            MemoEnt *e = &c->memo[hit];
            e->last_use = c->memo_clock;
            r->packed = e->packed;
            r->packed_length = e->packed_length;
            st->streams[r->kind].reused += 1;
            continue;
        }
        StreamJob *job = &jobs[njobs];
        job->data = r->data;
        job->length = r->length;
        job->kind = r->kind;
        job->level = r->level;
        job->keep = true;
        job_req[njobs] = i;
        njobs += 1;
    }
    run_stream_jobs(jobs, njobs, st);
    for (size_t j = 0; j < njobs; ++j) {
        StreamJob *job = &jobs[j];
        StreamReq *r = &reqs[job_req[j]];
        if (job->packed == NULL) {
            continue;                               /* (zlib failed: the stream is written as it is, and not kept) */
        }
        /* a stream equal to one kept earlier in this batch is written with the kept bytes (which are the same) */
        long kept = memo_find(c, r->data, r->length, r->level, hashes[job_req[j]]);
        if (kept >= 0 && c->memo[kept].last_use == c->memo_clock && !c->memo[kept].unverified) {
            free(job->packed);
            r->packed = c->memo[kept].packed;
            r->packed_length = c->memo[kept].packed_length;
            continue;
        }
        r->packed = job->packed;
        r->packed_length = job->packed_length;
        if (!memo_admit(c, r->kind, r->data, r->length, r->level, hashes[job_req[j]], job->packed, job->packed_length)) {
            r->owned = job->packed;
        }
    }
    free(jobs);
    free(job_req);
    free(hashes);
}

/* The body of a stream object of the given kind (everything after "N 0 obj\n") at the end of w->out: dictionary, data (deflated at
 * level > 0), endobj. */
static void stream_body(Pdf *w, struct PdfCache *c, PdfStreamKind kind, const uint8_t *data, size_t n, int level, const char *extra) {
    StreamReq r;
    memset(&r, 0, sizeof r);
    r.kind = kind;
    r.data = data;
    r.length = n;
    r.level = level;
    stream_batch(c, w->st, &r, 1);
    if (r.packed != NULL) {
        stream_write(&w->out, r.packed, r.packed_length, true, extra);
    } else {
        stream_write(&w->out, data, n, false, extra);
    }
    stream_req_free(&r);
}

/* The memo in a saved session: its entries read out, and put back (copied, and checked at their first use, memo_verified). */
size_t pdf_cached_streams(const TexState *s) {
    if (s->pdf == NULL || s->pdf->cache == NULL) {
        return 0;
    }
    return s->pdf->cache->nmemo;
}

void pdf_cached_stream(const TexState *s, size_t i, PdfCachedStream *out) {
    const MemoEnt *e = &s->pdf->cache->memo[i];
    memset(out, 0, sizeof *out);
    out->kind = e->kind;
    out->level = e->level;
    out->plain = e->plain;
    out->plain_length = e->plain_length;
    out->packed = e->packed;
    out->packed_length = e->packed_length;
    out->last_use = e->last_use;
}

/* False for an entry that cannot be one the memo made: a kind or level it does not keep, bytes that are not a zlib stream, a use
 * from the far future, an entry it holds already. An entry beyond the budget of this process is left out. */
bool pdf_cache_put_stream(TexState *s, const PdfCachedStream *in) {
    struct PdfCache *c = cache_of(s);
    if (in->kind != PDF_STREAM_FORM && in->kind != PDF_STREAM_OBJECT && in->kind != PDF_STREAM_IMAGE) {
        return false;
    }
    if (in->level < 1 || in->level > 9) {
        return false;
    }
    if (in->packed_length < 6 || in->packed[0] != 0x78 || in->last_use > ((uint64_t)1 << 62)) {
        return false;
    }
    uint64_t hash = memo_hash(in->plain, in->plain_length);
    if (memo_find(c, in->plain, in->plain_length, in->level, hash) >= 0) {
        return false;
    }
    size_t need = memo_entry_bytes(in->plain_length, in->packed_length);
    size_t budget = memo_budget(c);
    if (need > budget / 4 || c->memo_bytes + need > budget || c->nmemo >= MEMO_ENTRIES_MAX) {
        return true;                                /* (a smaller budget than the one that kept it: the memo is a cache) */
    }
    c->memo = xgrow(c->memo, &c->memocap, c->nmemo + 1, sizeof *c->memo, 16);
    MemoEnt *e = &c->memo[c->nmemo];
    memset(e, 0, sizeof *e);
    e->plain = bytes_copy(in->plain, in->plain_length);
    e->plain_length = in->plain_length;
    e->packed = bytes_copy(in->packed, in->packed_length);
    e->packed_length = in->packed_length;
    e->level = in->level;
    e->kind = in->kind;
    e->hash = hash;
    e->last_use = in->last_use;
    e->unverified = true;
    c->nmemo += 1;
    c->memo_bytes += need;
    if (in->last_use > c->memo_clock) {
        c->memo_clock = in->last_use;
    }
    memo_link_last(c);
    return true;
}

void pdf_stream_memo_encoder(char *out, size_t cap) {
    snprintf(out, cap, "zlib %s, chunks of %d bytes, window %d", zlibVersion(), (int)DEFLATE_CHUNK_BYTES, (int)DEFLATE_WINDOW_BYTES);
}

/* A font of an included figure that pdfTeX may replace (figure_fonts_collect, below). */
typedef struct {
    size_t item;                    /* the image's item, in p->items */
    size_t font_local;              /* the local numbers of the font's dictionary and descriptor among the copied objects */
    size_t desc_local;
    char *base_font;
    bool has_charset;
    char **charset;                 /* the names of the /CharSet as epdf_mark_glyphs splits it */
    size_t charset_count;
    char *encoding;                 /* "/Encoding << ... >>" as pdfTeX's epdf_write_enc writes the object */
    const uint8_t *body;            /* the dictionary's other entries (in the item's text) */
    size_t body_length;
    size_t pf_index;                /* the map entry's PdfFont, or SIZE_MAX: the font is copied as it is */
    size_t group;                   /* (fonts_plan) its program's group */
    size_t desc_obj;                /* (after fonts_plan) the descriptor of the program */
    char *new_base_font;            /* (after fonts_plan) the name of the program, with its subset tag */
} FigureFont;

typedef struct {
    FigureFont *fonts;
    size_t count;
    size_t capacity;
} FigureFonts;

/* How an included PDF page with a /Group gets it (pdfTeX's write_epdf, decided as the page or form that writes it was shipped): the
 * operation that writes the image (its code, IMGOP_*) and the number of the group object of the page or form that holds it. */
typedef struct {
    bool found;
    int code;
    long group_obj;
} ImageGroup;

/* The bytes of a copied object with its markers \001 N \002 replaced by the object numbers (first + N - 1), and the objects
 * `redirect` names (by local number, 0 for none, NULL for no such object) by other numbers: the descriptors
 * of the fonts pdfTeX replaces become its own. */
static void put_subst_redirect(StrBuf *out, const uint8_t *d, size_t n, long first, const size_t *redirect, size_t locals) {
    for (size_t i = 0; i < n; ++i) {
        if (d[i] != 1) {
            strbuf_append(out, d[i]);
            continue;
        }
        long v = 0;
        for (++i; i < n && d[i] != 2; ++i) {
            v = v * 10 + (d[i] - '0');
        }
        if (redirect != NULL && v >= 1 && (size_t)v <= locals && redirect[v] != 0) {
            strbuf_printf(out, "%zu", redirect[v]);
        } else {
            strbuf_printf(out, "%ld", first + v - 1);
        }
    }
}

/* The local numbers the markers of d[0..n) refer to that are not reached yet: marked and pushed (a redirected one is not followed). */
static void reach_markers(const uint8_t *d, size_t n, const size_t *redirect, size_t locals, bool *reached, size_t *stack, size_t *top) {
    for (size_t i = 0; i < n; ++i) {
        if (d[i] != 1) {
            continue;
        }
        size_t v = 0;
        for (++i; i < n && d[i] != 2; ++i) {
            v = v * 10 + (size_t)(d[i] - '0');
        }
        if (v < 1 || v > locals || redirect[v] != 0 || reached[v]) {
            continue;
        }
        reached[v] = true;
        stack[*top] = v;
        *top += 1;
    }
}

/* An included PDF page: the objects copied from its file, then the form. When pdfTeX replaces some of the page's fonts by its own
 * (figs, copyFont), their dictionaries are written anew and their descriptors become the program's, and the objects copied are
 * those the form still reaches: the figure's descriptors and font files that nothing else refers to are not written. */
static void write_pdf_image(TexState *s, Pdf *w, const PdfItem *it, int level, const ImageGroup *group, const FigureFonts *figs,
                            size_t num2) {
    size_t locals = (size_t)it->count[0];
    const uint8_t **body = xcalloc(locals + 1, sizeof *body);
    uint32_t *body_length = xcalloc(locals + 1, sizeof *body_length);
    const uint8_t **stream = xcalloc(locals + 1, sizeof *stream);
    uint32_t *stream_length = xcalloc(locals + 1, sizeof *stream_length);
    const uint8_t *p = it->blob + (size_t)it->bbox[2] + (size_t)it->bbox[3];
    for (size_t k = 1; k <= locals; ++k) {
        uint32_t len = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        p += 4;
        body[k] = p;
        body_length[k] = len;
        p += len;
        uint32_t slen = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        p += 4;
        stream[k] = p;
        stream_length[k] = slen;
        p += slen;
    }
    /* the fonts replaced: their figure font, by local number; the descriptors redirected */
    const FigureFont **replaced = xcalloc(locals + 1, sizeof *replaced);
    size_t *redirect = xcalloc(locals + 1, sizeof *redirect);
    bool any_replaced = false;
    size_t item_index = SIZE_MAX;
    for (size_t i = 0; figs != NULL && i < s->pdf->count && item_index == SIZE_MAX; ++i) {
        if (s->pdf->items[i] == it) {
            item_index = i;
        }
    }
    for (size_t f = 0; figs != NULL && f < figs->count; ++f) {
        const FigureFont *font = &figs->fonts[f];
        if (font->item != item_index || font->pf_index == SIZE_MAX) {
            continue;
        }
        replaced[font->font_local] = font;
        redirect[font->desc_local] = font->desc_obj;
        any_replaced = true;
    }
    /* the objects written: all of them, or those the form and its group reach */
    bool *reached = xcalloc(locals + 1, sizeof *reached);
    if (!any_replaced) {
        for (size_t k = 1; k <= locals; ++k) {
            reached[k] = true;
        }
    } else {
        size_t *stack = xcalloc(locals + 1, sizeof *stack);
        size_t top = 0;
        reach_markers(it->text + it->attr_off, it->attr_len, redirect, locals, reached, stack, &top);
        if (it->count[4] > 0) {
            reach_markers(it->text + it->count[3], (size_t)it->count[4], redirect, locals, reached, stack, &top);
        }
        while (top > 0) {
            top -= 1;
            size_t k = stack[top];
            if (replaced[k] != NULL) {
                reach_markers(replaced[k]->body, replaced[k]->body_length, redirect, locals, reached, stack, &top);
            } else {
                reach_markers(body[k], body_length[k], redirect, locals, reached, stack, &top);
            }
        }
        free(stack);
    }
    const size_t *map = NULL;
    if (any_replaced) {
        map = redirect;
    }
    for (size_t k = 1; k <= locals; ++k) {
        if (!reached[k]) {
            continue;
        }
        pdf_begin_obj_num(w, num2 + k - 1);
        if (replaced[k] != NULL) {
            /* copyFontDict: the other entries, then pdfTeX's descriptor, name and encoding */
            const FigureFont *font = replaced[k];
            put(&w->out, "<<\n");
            put_subst_redirect(&w->out, font->body, font->body_length, (long)num2, map, locals);
            strbuf_printf(&w->out, "/FontDescriptor %zu 0 R\n/BaseFont /%s\n", font->desc_obj, font->new_base_font);
            put(&w->out, font->encoding);
            put(&w->out, ">>\nendobj\n");
            continue;
        }
        put_subst_redirect(&w->out, body[k], body_length[k], (long)num2, map, locals);
        if (stream_length[k] > 0) {
            put(&w->out, "\nstream\n");
            strbuf_append_bytes(&w->out, stream[k], stream_length[k]);
            put(&w->out, "\nendstream");
        }
        put(&w->out, "\nendobj\n");
    }
    free(reached);
    free(replaced);
    StrBuf extra = {0};
    put_subst_redirect(&extra, it->text + it->attr_off, it->attr_len, (long)num2, map, locals);
    put(&extra, "\n");
    if (it->count[4] > 0) {
        const uint8_t *group_text = it->text + it->count[3];
        size_t group_len = (size_t)it->count[4];
        bool inline_group = true;
        if (group != NULL && group->found && (group->code & IMGOP_GROUP_INLINE) == 0 && group->group_obj > 0) {
            inline_group = false;
        }
        if (inline_group) {
            put(&extra, "/Group ");
            put_subst_redirect(&extra, group_text, group_len, (long)num2, map, locals);
            put(&extra, "\n");
        } else {
            put(&extra, "/Group ");
            put_ref(&extra, (size_t)group->group_obj);
            put(&extra, "\n");
            if (group->code & IMGOP_GROUP_OBJECT) {
                pdf_begin_obj_num(w, (size_t)group->group_obj);
                put_subst_redirect(&w->out, group_text, group_len, (long)num2, map, locals);
                put(&w->out, "\nendobj\n");
            }
        }
    }
    free(redirect);
    free(body);
    free(body_length);
    free(stream);
    free(stream_length);
    strbuf_append(&extra, 0);
    pdf_begin_obj_num(w, (size_t)it->num);
    int stream_level = 0;
    if (it->flags & OBJF_RAW) {
        stream_level = level;
    }
    stream_body(w, s->pdf->cache, PDF_STREAM_IMAGE, it->blob, (size_t)it->bbox[2], stream_level, (const char *)extra.data);
    strbuf_free(&extra);
}

static void make_image(TexState *s, Pdf *w, const PdfItem *it, int level, size_t num2) {
    if (it->flags & OBJF_PDF) { write_pdf_image(s, w, it, level, NULL, NULL, num2); return; }
    size_t mask = 0;
    const uint8_t *data = it->blob, *mdata = it->blob + (size_t)it->bbox[2];
    if (it->flags & OBJF_HASMASK) {
        mask = num2;
        pdf_begin_obj_num(w, mask);
        char *e = xmalloc(it->res_len + 2);
        memcpy(e, it->text + it->res_off, it->res_len);
        e[it->res_len] = '\n'; e[it->res_len + 1] = 0;
        stream_body(w, s->pdf->cache, PDF_STREAM_IMAGE, mdata, (size_t)it->bbox[3], level, e);
        free(e);
    }
    StrBuf extra = {0};
    strbuf_append_bytes(&extra, it->text + it->attr_off, it->attr_len);
    put(&extra, "\n");
    if (mask) strbuf_printf(&extra, "/SMask %zu 0 R\n", mask);
    strbuf_append(&extra, 0);
    pdf_begin_obj_num(w, (size_t)it->num);
    int stream_level = 0;
    if (it->flags & OBJF_RAW) {
        stream_level = level;
    }
    stream_body(w, s->pdf->cache, PDF_STREAM_IMAGE, data, (size_t)it->bbox[2], stream_level, (const char *)extra.data);
    strbuf_free(&extra);
}

/* The offset in `t` (an image written on its own) of object `num`. */
static size_t image_object_offset(const Pdf *t, size_t num) {
    return t->x[num - 1].offset;
}

/* An image, from the cache when it holds the same one (pdf_item_equal and the numbers), else written and kept. Its objects go into the
 * file as one blob, with their offsets in the cross-reference table. Its soft mask or the objects copied from a PDF page take the
 * writer's numbers from num2 on (write_extras). */
/* The page or form that writes image `num` (its operation marked IMGOP_WRITES), for the image's page group. */
static ImageGroup image_group(TexState *s, long num) {
    struct PdfState *p = s->pdf;
    ImageGroup g = { false, 0, 0 };
    for (size_t i = 0; i < p->count && !g.found; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE && it->kind != PI_XFORM) {
            continue;
        }
        item_ref_ops(it);
        for (size_t q = 0; q < it->nref_ops; ++q) {
            const POp *op = PDF_OP(it, it->ref_ops[q]);
            if (op->kind == PO_REFXIMAGE && op->font == num && (op->code & IMGOP_WRITES) != 0) {
                g.found = true;
                g.code = op->code;
                g.group_obj = it->num2;
                break;
            }
        }
    }
    return g;
}

static void write_image(TexState *s, Pdf *w, PdfItem *it, int level, const FigureFonts *figs, size_t num2) {
    struct PdfCache *c = s->pdf->cache;
    if ((it->flags & OBJF_PDF) && it->count[4] > 0) {
        /* (a page with a group: how it is written depends on the pages that show it, so it is written each time, not cached) */
        ImageGroup group = image_group(s, it->num);
        write_pdf_image(s, w, it, level, &group, figs, num2);
        return;
    }
    if ((it->flags & OBJF_PDF) && it->count[8] > 0) {
        /* (a page with fonts pdfTeX may replace: what is written depends on the fonts of the file, so it is not cached) */
        write_pdf_image(s, w, it, level, NULL, figs, num2);
        return;
    }
    ImgEnt *e = NULL;
    for (size_t i = 0; i < c->nimgs && e == NULL; ++i) {
        ImgEnt *x = &c->imgs[i];
        if (x->level != level || x->num != it->num || x->num2 != (long)num2 || x->count0 != it->count[0]) {
            continue;
        }
        if (pdf_item_equal(x->item, it)) {
            e = x;
        }
    }
    if (e == NULL) {
        Pdf t;
        memset(&t, 0, sizeof t);
        t.st = w->st;
        make_image(s, &t, it, level, num2);
        c->imgs = xgrow(c->imgs, &c->imgcap, c->nimgs + 1, sizeof *c->imgs, 8);
        e = &c->imgs[c->nimgs];
        c->nimgs += 1;
        memset(e, 0, sizeof *e);
        e->item = pdf_item_retain(it);
        e->level = level;
        e->num = it->num;
        e->num2 = (long)num2;
        e->count0 = it->count[0];
        if (it->flags & OBJF_PDF) {
            e->nobj = (size_t)it->count[0] + 1;
            e->pdf_off = xmalloc(e->nobj * sizeof *e->pdf_off);
            for (long k = 0; k < it->count[0]; ++k) {
                e->pdf_off[k] = image_object_offset(&t, num2 + (size_t)k);
            }
            e->pdf_off[e->nobj - 1] = image_object_offset(&t, (size_t)it->num);
        } else if (it->flags & OBJF_HASMASK) {
            e->nobj = 2;
            e->objnum[0] = num2;
            e->off[0] = image_object_offset(&t, num2);
            e->objnum[1] = (size_t)it->num;
            e->off[1] = image_object_offset(&t, (size_t)it->num);
        } else {
            e->nobj = 1;
            e->objnum[0] = (size_t)it->num;
            e->off[0] = image_object_offset(&t, (size_t)it->num);
        }
        e->len = t.out.length;
        e->body = t.out.data;               /* (the cache takes the bytes) */
        t.out.data = NULL;
        tex_md5(e->body, e->len, e->digest);
        asm_free(&t);
    }
    e->used = true;
    for (size_t k = 0; k < e->nobj; ++k) {
        size_t num = 0;
        size_t off = 0;
        if (e->pdf_off != NULL) {
            if (k + 1 < e->nobj) {
                num = (size_t)(e->num2 + (long)k);
            } else {
                num = (size_t)e->num;
            }
            off = e->pdf_off[k];
        } else {
            num = e->objnum[k];
            off = e->off[k];
        }
        pdf_xgrow(w, num);
        w->x[num - 1].offset = pdf_pos(w) + off;
        if (num > w->nmax) {
            w->nmax = num;
        }
    }
    pdf_blob(w, e->body, e->len, e->digest);
}

/* Writes everything that follows the pages and the catalog. */
/* A set of destination names (positions in a NameEnt array), found by a hash of their bytes and compared in full: the names of a
 * file are looked up once for each destination, link and outline, and a scan of the names for each was quadratic in them. */
typedef struct {
    size_t *slots;                  /* position + 1, or 0 */
    size_t mask;
} NameSet;

/* (hash_mix leaves the low bits, which choose a slot, blind to the high bytes of each word: names such as "page.1001" and "page.1101"
 * fell into one slot. The bits are mixed once more, as MurmurHash3's finaliser does.) */
static uint64_t name_hash(const uint8_t *key, size_t len) {
    uint64_t h = 1469598103934665603ull;
    if (len > 0) {
        h = hash_mix(h, key, len);
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

static void name_set_init(NameSet *set, size_t expected) {
    size_t n = 16;
    while (n < 2 * expected + 2) {
        n = n * 2;
    }
    set->slots = xcalloc(n, sizeof *set->slots);
    set->mask = n - 1;
}

static void name_set_free(NameSet *set) {
    free(set->slots);
    set->slots = NULL;
}

static bool name_set_has(const NameSet *set, const NameEnt *names, const uint8_t *key, size_t len, uint64_t hash) {
    size_t at = (size_t)hash & set->mask;
    while (set->slots[at] != 0) {
        const NameEnt *e = &names[set->slots[at] - 1];
        if (e->klen == len && (len == 0 || memcmp(e->key, key, len) == 0)) {
            return true;
        }
        at = (at + 1) & set->mask;
    }
    return false;
}

/* (the set holds at most the names it was made for: a destination, a link or an outline adds one at most) */
static void name_set_add(NameSet *set, const NameEnt *names, size_t index) {
    const NameEnt *e = &names[index];
    size_t at = (size_t)e->hash & set->mask;
    while (set->slots[at] != 0) {
        at = (at + 1) & set->mask;
    }
    set->slots[at] = index + 1;
}

/* ---- the last definition of an object number ----
 * A number of \pdfobj, \pdfxform or \pdfximage may be defined by more than one item (useobjnum); the last one is written. The index
 * holds, for each kind and number, the position of its last item, so that following a reference costs one look-up instead of a scan
 * of the items (derived data, made for each file). */
typedef struct {
    long *at;                       /* [kind * (max + 1) + num]: the item's position, or -1 */
    long max;                       /* the largest number defined */
} LastDefs;

static int last_def_kind(int kind) {
    switch (kind) {
    case PI_OBJ:
        return 0;
    case PI_XFORM:
        return 1;
    case PI_XIMAGE:
        return 2;
    default:
        return -1;
    }
}

static void last_defs_build(LastDefs *d, PdfItem *const *items, size_t count) {
    d->max = 0;
    for (size_t i = 0; i < count; ++i) {
        const PdfItem *it = items[i];
        if (last_def_kind(it->kind) >= 0 && it->num > d->max) {
            d->max = it->num;
        }
    }
    size_t slots = 3 * ((size_t)d->max + 1);
    d->at = xmalloc(slots * sizeof *d->at);
    for (size_t k = 0; k < slots; ++k) {
        d->at[k] = -1;
    }
    bool first_wins = pdf_fault("lastdef");                 /* (fault: the first definition is the one) */
    for (size_t i = 0; i < count; ++i) {
        const PdfItem *it = items[i];
        int kind = last_def_kind(it->kind);
        if (kind < 0 || it->num < 0) {
            continue;
        }
        size_t slot = (size_t)kind * ((size_t)d->max + 1) + (size_t)it->num;
        if (first_wins && d->at[slot] >= 0) {
            continue;
        }
        d->at[slot] = (long)i;
    }
}

static void last_defs_free(LastDefs *d) {
    free(d->at);
    d->at = NULL;
}

/* The position of the last item of `kind` (PI_OBJ, PI_XFORM, PI_XIMAGE) defining number `num`, or -1. */
static long last_def(const LastDefs *d, int kind, long num) {
    int k = last_def_kind(kind);
    if (k < 0 || num < 0 || num > d->max) {
        return -1;
    }
    return d->at[(size_t)k * ((size_t)d->max + 1) + (size_t)num];
}

/* The objects item j (a page or a written form) refers to are written; a form newly written is added to the work list. */
static void emit_references(const LastDefs *defs, const struct PdfState *p, size_t j, bool *emit, size_t *work, size_t *nwork) {
    PdfItem *src = p->items[j];
    item_ref_ops(src);
    if (src->nobj_refs == 0) {
        return;                         /* (most pages: their annotations and destinations are not objects of this kind) */
    }
    for (size_t q = 0; q < src->nref_ops; ++q) {
        const POp *op = PDF_OP(src, src->ref_ops[q]);
        int want = -1;
        if (op->kind == PO_REFOBJ) {
            want = PI_OBJ;
        } else if (op->kind == PO_REFXFORM) {
            want = PI_XFORM;
        } else if (op->kind == PO_REFXIMAGE) {
            want = PI_XIMAGE;
        }
        if (want < 0) {
            continue;
        }
        long i = last_def(defs, want, op->font);
        if (i < 0 || emit[i]) {
            continue;
        }
        emit[i] = true;
        if (want == PI_XFORM) {
            work[*nwork] = (size_t)i;
            *nwork += 1;
        }
    }
}

/* ---- blocks of objects after the pages (ObjBlock) ---- */

static void key_put_size(StrBuf *key, size_t value) {
    strbuf_append_bytes(key, (const uint8_t *)&value, sizeof value);
}

/* Whether block b was made from this key (compared in full; fault, NUTEX_FAULT=objblock: from any key of the same length). */
static bool obj_block_matches(const ObjBlock *b, const StrBuf *key, bool fault) {
    if (!b->valid || b->key_length != key->length) {
        return false;
    }
    if (fault) {
        return true;
    }
    if (key->length == 0) {
        return true;
    }
    return memcmp(b->key, key->data, key->length) == 0;
}

/* Block b goes into the file again: its objects are entered in the table at their offsets (those numbered in sequence must be the
 * next numbers), and its bytes are a blob. */
static void obj_block_place(TexState *s, Pdf *w, const ObjBlock *b) {
    size_t start = pdf_pos(w);
    for (size_t k = 0; k < b->nobjs; ++k) {
        const SpanObj *o = &b->objs[k];
        pdf_xgrow(w, o->num);
        if (o->sequential) {
            if (w->nx + 1 != o->num) {
                tex_fatal(s, "This can't happen (block object number)");
            }
            w->nx = o->num;
        }
        if (o->num > w->nmax) {
            w->nmax = o->num;
        }
        w->x[o->num - 1].offset = start + o->off;
    }
    if (b->length > 0) {
        pdf_blob(w, b->bytes, b->length, b->digest);
    }
}

/* The objects just written from start_out (small bytes; start_pos in the file) become block b, made from `key`: the bytes are copied
 * into it and go into the file as its blob. `nums` are the objects written, `sequential` whether each was numbered in sequence. */
static void obj_block_keep(Pdf *w, ObjBlock *b, size_t start_out, size_t start_pos, const size_t *nums, const bool *sequential, size_t count,
                           const StrBuf *key) {
    pdf_retire(w, b->bytes);                /* (a blob of an earlier page with the same entry may point into it) */
    b->bytes = NULL;
    obj_block_free(b);
    b->length = w->out.length - start_out;
    b->bytes = bytes_copy(w->out.data + start_out, b->length);
    tex_md5(b->bytes, b->length, b->digest);
    b->objs = xmalloc((count + 1) * sizeof *b->objs);
    for (size_t k = 0; k < count; ++k) {
        b->objs[k].num = nums[k];
        b->objs[k].off = w->x[nums[k] - 1].offset - start_pos;
        b->objs[k].sequential = sequential[k];
    }
    b->nobjs = count;
    b->key = bytes_copy(key->data, key->length);
    b->key_length = key->length;
    b->valid = true;
    w->out.length = start_out;
    if (b->length > 0) {
        pdf_blob(w, b->bytes, b->length, b->digest);
    }
}

static void write_extras(TexState *s, Pdf *w, size_t R, size_t catalog_num, size_t pages_num, size_t info_num, const size_t *dnum,
                         const NamedPage *named, size_t nnamed, int level, const bool *emit,
                         const LastDefs *defs, const int *font_num, int nfont, const long *font_order, const size_t *font_obj,
                         const FigureFonts *figs) {
    struct PdfState *p = s->pdf;
    (void)info_num;
    /* the objects that are written: raw objects, forms and images (the last definition of each number), in the order of the items.
     * The streams of the forms and stream objects are made first and deflated together (stream_batch); images are written by
     * write_image. */
    PdfItem **outs = xcalloc(p->count + 1, sizeof *outs);
    size_t nout = 0;
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_OBJ && it->kind != PI_XFORM && it->kind != PI_XIMAGE) {
            continue;
        }
        if (!emit[i]) {
            continue;
        }
        if (last_def(defs, it->kind, it->num) != (long)i) {
            continue;                       /* (a later item defines the number again) */
        }
        if ((it->flags & OBJF_DVNULL) != 0) {
            /* (the null of an xdvipdfmx name referred to before it was made: not written when the name became a form or an image) */
            if (last_def(defs, PI_XFORM, it->num) >= 0 || last_def(defs, PI_XIMAGE, it->num) >= 0) {
                continue;
            }
        }
        outs[nout] = it;
        nout += 1;
    }
    StreamReq *reqs = xcalloc(nout + 1, sizeof *reqs);
    StrBuf *contents = xcalloc(nout + 1, sizeof *contents);
    StrBuf *extras = xcalloc(nout + 1, sizeof *extras);
    for (size_t k = 0; k < nout; ++k) {
        PdfItem *it = outs[k];
        StreamReq *r = &reqs[k];
        StrBuf *extra = &extras[k];
        if (it->kind == PI_XIMAGE) {
            continue;
        }
        if (it->kind == PI_XFORM) {
            page_content(s, it, &contents[k], NULL, font_num);
            num_digits = it->digits;
            if (num_digits < 0) {
                num_digits = 0;
            }
            if (num_digits > 5) {
                num_digits = 5;
            }
            put(extra, "/Type /XObject\n/Subtype /Form\n");
            if (it->attr_len) {
                strbuf_append_bytes(extra, it->text + it->attr_off, it->attr_len);
                put(extra, "\n");
            }
            put(extra, "/BBox [0 0 ");
            put_num(extra, it->width * BP_PER_SP);
            put(extra, " ");
            put_num(extra, it->height * BP_PER_SP);
            put(extra, "]\n/FormType 1\n/Matrix [1 0 0 1 0 0]\n/Resources <<\n");
            if (it->res_len) {
                strbuf_append_bytes(extra, it->text + it->res_off, it->res_len);
                put(extra, "\n");
            }
            StrBuf fonts = {0};
            for (int f = 0; f < nfont; ++f) {
                bool used = false;
                for (size_t q = 0; q < it->nops && !used; ++q) {
                    used = PDF_OP(it, q)->kind == PO_CHAR && font_root(s, PDF_OP(it, q)->font) == font_order[f];
                }
                if (used) {
                    strbuf_printf(&fonts, " /F%d %zu 0 R", f + 1, font_obj[f]);
                }
            }
            /* (pdfTeX names /Font and /Text only for a form that uses a font) */
            write_procset(extra, it, fonts.length > 0);
            if (fonts.length > 0) {
                put(extra, "/Font <<");
                strbuf_append_bytes(extra, fonts.data, fonts.length);
                put(extra, " >>\n");
            }
            strbuf_free(&fonts);
            write_xobject_resources(extra, it);
            write_alpha_resources(s, extra, it);
            put(extra, ">>\n");
            strbuf_append(extra, 0);
            r->kind = PDF_STREAM_FORM;
            r->data = contents[k].data;
            r->length = contents[k].length;
            r->level = it->compress;
            continue;
        }
        if (it->flags & OBJF_STREAM) {
            if (it->attr_len) {
                strbuf_append_bytes(extra, it->text + it->attr_off, it->attr_len);
                put(extra, "\n");
            }
            strbuf_append(extra, 0);
            r->kind = PDF_STREAM_OBJECT;
            r->data = it->text + it->res_off;
            r->length = it->res_len;
            /* pdfTeX deflates a stream object by the level in force when it writes it: an \immediate one where \pdfobj is, the
             * others with the file (NuTeX takes the level of the first page for those) */
            if (it->flags & OBJF_IMMEDIATE) {
                r->level = it->compress;
            } else {
                r->level = level;
            }
        }
    }
    stream_batch(s->pdf->cache, w->st, reqs, nout);
    bool png_group_written = false;
    for (size_t k = 0; k < nout; ++k) {
        PdfItem *it = outs[k];
        StreamReq *r = &reqs[k];
        if (it->kind == PI_XIMAGE) {
            /* the soft mask or the objects copied from a PDF page: numbers of the writer's, after those written so far */
            size_t extras = 0;
            if (it->flags & OBJF_PDF) {
                extras = (size_t)it->count[0];
            } else if (it->flags & OBJF_HASMASK) {
                extras = 1;
            }
            size_t num2 = 0;
            if (extras > 0) {
                num2 = w->nx + 1;
                w->nx += extras;
                pdf_xgrow(w, w->nx);
            }
            write_image(s, w, it, level, figs, num2);
            if (it->count[6] > 0 && !png_group_written) {
                /* pdfTeX's write_additional_png_objects: the group once, with the first such image written */
                png_group_written = true;
                pdf_begin_obj_num(w, (size_t)it->count[6]);
                if (level == 0) {
                    put(&w->out, "%PTEX Group needed for transparent pngs\n");
                }
                put(&w->out, "<</Type/Group /S/Transparency /CS/DeviceRGB /I true>>\nendobj\n");
            }
            continue;
        }
        pdf_begin_obj_num(w, (size_t)it->num);
        if (it->kind == PI_XFORM || (it->flags & OBJF_STREAM)) {
            const char *extra = (const char *)extras[k].data;
            if (r->packed != NULL) {
                stream_write(&w->out, r->packed, r->packed_length, true, extra);
            } else {
                stream_write(&w->out, r->data, r->length, false, extra);
            }
        } else {
            strbuf_append_bytes(&w->out, it->text + it->res_off, it->res_len);
            put(&w->out, "\nendobj\n");
        }
    }
    for (size_t k = 0; k < nout; ++k) {
        stream_req_free(&reqs[k]);
        strbuf_free(&contents[k]);
        strbuf_free(&extras[k]);
    }
    free(reqs);
    free(contents);
    free(extras);
    free(outs);
    /* destinations: named ones are objects of the name tree, numbered ones have the object numbers reserved for them */
    size_t noutlines = 0;
    for (size_t i = 0; i < p->count; ++i) {
        if (p->items[i]->kind == PI_OUTLINE) {
            noutlines += 1;
        }
    }
    const PdfItem **outlines = xmalloc((noutlines + 1) * sizeof *outlines);
    {
        size_t k = 0;
        for (size_t i = 0; i < p->count; ++i) {
            if (p->items[i]->kind == PI_OUTLINE) {
                outlines[k] = p->items[i];
                k += 1;
            }
        }
    }
    size_t ndests = 0;
    size_t nlinks = 0;
    for (size_t k = 0; k < nnamed; ++k) {
        ndests += named[k].names->ndests;
        nlinks += named[k].names->nlinks;
    }
    NameEnt *names = xmalloc((ndests + nlinks + noutlines + 1) * sizeof *names);
    size_t nnames = 0;
    NameSet set;
    name_set_init(&set, ndests + nlinks + noutlines);
    size_t firstpage = dnum[0];
    /* each page's destinations are a block of its cache entry: the number each is written under is worked out first (the name set
     * decides which named ones are left out), and the block is used again when the page dictionary's number and those numbers are
     * the ones it was written for (the entry is the page's content, so the arrays are the same) */
    StrBuf key = {0};
    bool fault_objblock = pdf_fault("objblock");
    size_t *nums = NULL;                    /* the objects written, in order */
    bool *sequential = NULL;
    size_t *dest_obj = NULL;                /* the number of each destination of the page, 0 when it is left out */
    size_t nums_cap = 0;
    for (size_t k = 0; k < nnamed; ++k) {
        const NamedPage *np = &named[k];
        const PdfItem *it = np->item;
        size_t page_obj = dnum[np->page - 1];
        size_t nd = np->names->ndests;
        if (nd == 0) {
            continue;
        }
        if (nd > nums_cap) {
            nums_cap = nd;
            nums = xrealloc(nums, nums_cap * sizeof *nums);
            sequential = xrealloc(sequential, nums_cap * sizeof *sequential);
            dest_obj = xrealloc(dest_obj, nums_cap * sizeof *dest_obj);
        }
        key.length = 0;
        key_put_size(&key, page_obj);
        key_put_size(&key, nd);
        size_t next = w->nx + 1;
        size_t written = 0;
        for (size_t i = 0; i < nd; ++i) {
            const ItemName *d = &np->names->dests[i];
            const POp *op = PDF_OP(it, d->op);
            size_t obj = 0;
            if (op->code) {
                obj = (size_t)cell_peek(s, CELL(REGION_PSEUDO, PS_DESTOBJ_BASE + (uint32_t)(op->font + 65536)));
                if (obj == 0) {
                    /* (a numbered destination reserves its number when it is made: 0 here would write before the table) */
                    tex_fatal(s, "a numbered destination without an object number (internal error)");
                }
                nums[written] = obj;
                sequential[written] = false;
                written += 1;
            } else {
                const uint8_t *name = item_name_key(np->names, d);
                if (!name_set_has(&set, names, name, d->klen, d->hash)) {
                    /* (the first of two destinations with one name stays) */
                    obj = next;
                    next += 1;
                    names[nnames].key = name;
                    names[nnames].klen = d->klen;
                    names[nnames].obj = obj;
                    names[nnames].hash = d->hash;
                    name_set_add(&set, names, nnames);
                    nnames += 1;
                    nums[written] = obj;
                    sequential[written] = true;
                    written += 1;
                }
            }
            dest_obj[i] = obj;
            key_put_size(&key, obj);
        }
        ObjBlock *block = &np->entry->dests;
        if (obj_block_matches(block, &key, fault_objblock)) {
            obj_block_place(s, w, block);
            continue;
        }
        size_t start_out = w->out.length;
        size_t start_pos = pdf_pos(w);
        size_t at = 0;
        for (size_t i = 0; i < nd; ++i) {
            const ItemName *d = &np->names->dests[i];
            const POp *op = PDF_OP(it, d->op);
            if (dest_obj[i] == 0) {
                continue;                                         /* (left out: its name was given before) */
            }
            at += 1;
            if (op->code) {
                pdf_begin_obj_num(w, dest_obj[i]);
                put_dest_array(w, np->names, d, page_obj);
                put(&w->out, "\nendobj\n");
                continue;
            }
            size_t got = pdf_open_next_object(w);
            if (got != dest_obj[i]) {
                tex_fatal(s, "This can't happen (destination object number)");
            }
            put(&w->out, "<< /D ");
            put_dest_array(w, np->names, d, page_obj);
            put(&w->out, " >>\nendobj\n");
        }
        if (at != written) {
            tex_fatal(s, "This can't happen (destination numbers)");
        }
        obj_block_keep(w, block, start_out, start_pos, nums, sequential, written, &key);
    }
    free(nums);
    free(sequential);
    free(dest_obj);
    /* the destinations that were only referred to (by a link or an outline) are replaced by one that shows the first page */
    size_t fixed_obj = 0;
    for (size_t k = 0; k < nnamed + noutlines; ++k) {
        size_t count = 1;
        if (k < nnamed) {
            count = named[k].names->nlinks;
        }
        for (size_t i = 0; i < count; ++i) {
            const uint8_t *nm = NULL;
            size_t len = 0;
            uint64_t hash = 0;
            if (k < nnamed) {
                const ItemName *l = &named[k].names->links[i];
                nm = item_name_key(named[k].names, l);
                len = l->klen;
                hash = l->hash;
            } else {
                const PdfItem *o = outlines[k - nnamed];
                const uint8_t *act = o->text + o->res_off;
                const uint8_t *soh = memchr(act, 1, o->res_len);
                nm = act;
                if (soh != NULL) {
                    len = (size_t)(soh - act);
                }
                hash = name_hash(nm, len);
            }
            if (len == 0) {
                continue;
            }
            if (name_set_has(&set, names, nm, len, hash)) {
                continue;
            }
            if (!fixed_obj) {
                fixed_obj = pdf_open_next_object(w);
                strbuf_printf(&w->out, "[%zu 0 R /Fit]\nendobj\n", firstpage);
            }
            names[nnames].key = nm;
            names[nnames].klen = len;
            names[nnames].obj = fixed_obj;
            names[nnames].hash = hash;
            name_set_add(&set, names, nnames);
            nnames += 1;
        }
    }
    name_set_free(&set);
    /* outlines */
    typedef struct { const PdfItem *it; long count; long parent, first, last, prev, next; } Ol;  /* count: \\pdfoutline's count */
    Ol *ol = NULL;
    long *shown = NULL;                 /* for each entry: the entries below it that are shown when it is open */
    size_t nol = noutlines;
    size_t outline_root = 0;
    /* the entries are a block of the cache, made from the outline items (held by the cache, so equal pointers are the same items)
     * and the number of their root */
    bool outlines_placed = false;
    if (nol) {
        struct PdfCache *cache = p->cache;
        outline_root = w->nx + 1;
        key.length = 0;
        key_put_size(&key, outline_root);
        key_put_size(&key, nol);
        strbuf_append_bytes(&key, (const uint8_t *)outlines, nol * sizeof *outlines);
        if (obj_block_matches(&cache->outlines, &key, fault_objblock)) {
            obj_block_place(s, w, &cache->outlines);
            outlines_placed = true;
        }
    }
    size_t outlines_out = w->out.length;
    size_t outlines_pos = pdf_pos(w);
    if (nol && !outlines_placed) {
        ol = xcalloc(nol, sizeof *ol);
        for (size_t k = 0; k < nol; ++k) {
            ol[k].it = outlines[k];
            ol[k].parent = -1;
            ol[k].first = -1;
            ol[k].last = -1;
            ol[k].prev = -1;
            ol[k].next = -1;
            ol[k].count = outlines[k]->num;
        }
        /* an entry of xdvipdfmx's pdf:outline (OUTLINE_LEVEL) has a level, not a count: its count is the number of entries after it,
         * up to the first of its level or above, that are not below another of them (its children), negative when it is closed */
        for (size_t k = 0; k < nol; ++k) {
            if ((outlines[k]->flags & OUTLINE_LEVEL) == 0) {
                continue;
            }
            long level = outlines[k]->num;
            long children = 0;
            size_t j = k + 1;
            while (j < nol && (outlines[j]->flags & OUTLINE_LEVEL) != 0 && outlines[j]->num > level) {
                long child_level = outlines[j]->num;
                children += 1;
                j += 1;
                while (j < nol && (outlines[j]->flags & OUTLINE_LEVEL) != 0 && outlines[j]->num > child_level) {
                    j += 1;
                }
            }
            if ((outlines[k]->flags & OUTLINE_CLOSED) != 0) {
                ol[k].count = -children;
            } else {
                ol[k].count = children;
            }
        }
        /* the tree: an entry with count n (or -n, closed) has the n entries that come next, and the entries below those, as its
         * children; the entry that comes after them belongs to the parent of the entry (pdfTeX, as a table of contents with
         * chapters, sections and subsections is written). `left` is the number of children an owner still waits for. */
        long *stack_parent = xmalloc(nol * sizeof *stack_parent), *stack_left = xmalloc(nol * sizeof *stack_left);
        size_t sp = 0;
        long root_last = -1;
        for (size_t i = 0; i < nol; ++i) {
            while (sp > 0 && stack_left[sp - 1] <= 0) --sp;
            long parent = sp ? stack_parent[sp - 1] : -1;
            if (sp > 0) stack_left[sp - 1] -= 1;
            ol[i].parent = parent;
            long *last = parent < 0 ? &root_last : &ol[parent].last;
            long *first = parent < 0 ? NULL : &ol[parent].first;
            if (*last >= 0) { ol[*last].next = (long)i; ol[i].prev = *last; }
            else if (first) *first = (long)i;
            *last = (long)i;
            long own = ol[i].count;
            if (own < 0) {
                own = -own;
            }
            if (own > 0) { stack_parent[sp] = (long)i; stack_left[sp] = own; ++sp; }
        }
        free(stack_parent); free(stack_left);
        /* /Count of an entry: the entries below it that show when it is open (the open ones among them counting their own below),
         * negative when it is closed; of the root: the same for the top level */
        shown = xcalloc(nol, sizeof *shown);
        for (size_t i = nol; i-- > 0;) {
            long total = 0;
            for (long c = ol[i].first; c >= 0; c = ol[c].next) {
                total += 1;
                if (ol[c].count > 0) {
                    total += shown[c];
                }
            }
            shown[i] = total;
        }
        /* numbers: the root, then the entries */
        if (outline_root != w->nx + 1) {
            tex_fatal(s, "This can't happen (outline numbers)");
        }
        long root_first = -1, root_visible = 0;
        for (size_t i = 0; i < nol; ++i) {
            if (ol[i].parent >= 0) {
                continue;
            }
            if (root_first < 0) {
                root_first = (long)i;
            }
            root_visible += 1;
            if (ol[i].count > 0) {
                root_visible += shown[i];
            }
        }
        /* the user actions are objects of their own after the entries, numbered in the order of their entries among those that
         * have one (not by the entry's index among all entries) */
        size_t *action_obj = xcalloc(nol, sizeof *action_obj);
        size_t next_action_obj = outline_root + 1 + nol;
        for (size_t i = 0; i < nol; ++i) {
            const PdfItem *it = ol[i].it;
            if ((it->flags & 1) && (it->flags & 2)) {
                action_obj[i] = next_action_obj;
                next_action_obj += 1;
            }
        }
        pdf_open_next_object(w);
        strbuf_printf(&w->out, "<< /Type /Outlines /First %zu 0 R /Last %zu 0 R /Count %ld >>\nendobj\n", outline_root + 1 + (size_t)root_first, outline_root + 1 + (size_t)root_last, root_visible);
        for (size_t i = 0; i < nol; ++i) {
            const PdfItem *it = ol[i].it;
            pdf_open_next_object(w);
            put(&w->out, "<< /Title (");
            strbuf_append_bytes(&w->out, it->text + it->attr_off, it->attr_len);
            put(&w->out, ")");
            const uint8_t *act = it->text + it->res_off;
            const uint8_t *soh = memchr(act, 1, it->res_len), *soh2 = soh ? memchr(soh + 1, 1, it->res_len - (size_t)(soh - act) - 1) : NULL;
            if (it->flags & 1) {
                if (it->flags & 2) {
                    /* a user action is an object of its own, holding the text as it was written */
                    put(&w->out, " /A ");
                    put_ref(&w->out, action_obj[i]);
                } else {
                    put(&w->out, " /A ");
                    strbuf_append_bytes(&w->out, soh2 + 1, it->res_len - (size_t)(soh2 + 1 - act));
                }
            }
            size_t parent_obj = outline_root;
            if (ol[i].parent >= 0) {
                parent_obj = outline_root + 1 + (size_t)ol[i].parent;
            }
            put(&w->out, " /Parent ");
            put_ref(&w->out, parent_obj);
            if (ol[i].prev >= 0) {
                put(&w->out, " /Prev ");
                put_ref(&w->out, outline_root + 1 + (size_t)ol[i].prev);
            }
            if (ol[i].next >= 0) {
                put(&w->out, " /Next ");
                put_ref(&w->out, outline_root + 1 + (size_t)ol[i].next);
            }
            if (ol[i].first >= 0) {
                put(&w->out, " /First ");
                put_ref(&w->out, outline_root + 1 + (size_t)ol[i].first);
                put(&w->out, " /Last ");
                put_ref(&w->out, outline_root + 1 + (size_t)ol[i].last);
            }
            if (ol[i].count != 0 && ol[i].first >= 0) {
                long count_shown = shown[i];
                if (ol[i].count < 0) {
                    count_shown = -count_shown;
                }
                strbuf_printf(&w->out, " /Count %ld", count_shown);
            }
            if (soh && soh2 && soh2 > soh + 1) { put(&w->out, " "); strbuf_append_bytes(&w->out, soh + 1, (size_t)(soh2 - soh - 1)); }
            put(&w->out, " >>\nendobj\n");
        }
        for (size_t i = 0; i < nol; ++i) {
            const PdfItem *it = ol[i].it;
            if (!((it->flags & 1) && (it->flags & 2))) continue;
            const uint8_t *act = it->text + it->res_off;
            const uint8_t *soh = memchr(act, 1, it->res_len), *soh2 = soh ? memchr(soh + 1, 1, it->res_len - (size_t)(soh - act) - 1) : NULL;
            size_t got = pdf_open_next_object(w);
            if (got != action_obj[i]) {
                tex_fatal(s, "This can't happen (outline action numbers)");
            }
            strbuf_append_bytes(&w->out, soh2 + 1, it->res_len - (size_t)(soh2 + 1 - act));
            put(&w->out, "\nendobj\n");
        }
        free(action_obj);
        struct PdfCache *cache = p->cache;
        size_t count = w->nx - outline_root + 1;
        size_t *onums = xmalloc(count * sizeof *onums);
        bool *oseq = xmalloc(count * sizeof *oseq);
        for (size_t k = 0; k < count; ++k) {
            onums[k] = outline_root + k;
            oseq[k] = true;
        }
        obj_block_keep(w, &cache->outlines, outlines_out, outlines_pos, onums, oseq, count, &key);
        free(onums);
        free(oseq);
        for (size_t k = 0; k < cache->noutline_items; ++k) {
            pdf_item_release(cache->outline_items[k]);
        }
        free(cache->outline_items);
        cache->outline_items = xmalloc(nol * sizeof *cache->outline_items);
        for (size_t k = 0; k < nol; ++k) {
            cache->outline_items[k] = pdf_item_retain((PdfItem *)outlines[k]);
        }
        cache->noutline_items = nol;
    }
    /* the name tree */
    size_t names_root = 0;
    bool names_placed = false;
    if (nnames) {
        names_sort(&p->cache->names, names, nnames);
        /* a block of the cache, made from the names in order with their numbers and the number it begins at */
        key.length = 0;
        key_put_size(&key, w->nx + 1);
        key_put_size(&key, nnames);
        for (size_t k = 0; k < nnames; ++k) {
            key_put_size(&key, names[k].klen);
            strbuf_append_bytes(&key, names[k].key, names[k].klen);
            key_put_size(&key, names[k].obj);
        }
        if (obj_block_matches(&p->cache->name_tree, &key, fault_objblock)) {
            obj_block_place(s, w, &p->cache->name_tree);
            names_root = w->nx;                 /* (the root is the last object of the tree) */
            names_placed = true;
        }
    }
    if (nnames && !names_placed) {
        size_t tree_out = w->out.length;
        size_t tree_pos = pdf_pos(w);
        size_t tree_first = w->nx + 1;
        enum { FANOUT = 6 };
        size_t n_nodes = (nnames + FANOUT - 1) / FANOUT;
        size_t *node_obj = xmalloc(n_nodes * sizeof *node_obj);
        NameEnt *lim = xmalloc(n_nodes * sizeof *lim * 2);       /* first and last key of each node */
        for (size_t nd = 0; nd < n_nodes; ++nd) {
            size_t lo = nd * FANOUT, hi = lo + FANOUT < nnames ? lo + FANOUT : nnames;
            node_obj[nd] = pdf_open_next_object(w);
            put(&w->out, "<< /Names [");
            for (size_t k = lo; k < hi; ++k) {
                put(&w->out, "(");
                strbuf_append_bytes(&w->out, names[k].key, names[k].klen);
                put(&w->out, ") ");
                put_ref(&w->out, names[k].obj);
                put(&w->out, " ");
            }
            put(&w->out, "] /Limits [(");
            strbuf_append_bytes(&w->out, names[lo].key, names[lo].klen);
            put(&w->out, ") (");
            strbuf_append_bytes(&w->out, names[hi - 1].key, names[hi - 1].klen);
            put(&w->out, ")] >>\nendobj\n");
            lim[2 * nd] = names[lo]; lim[2 * nd + 1] = names[hi - 1];
        }
        while (n_nodes > 1) {
            size_t parents = (n_nodes + FANOUT - 1) / FANOUT;
            size_t *pobj = xmalloc(parents * sizeof *pobj);
            NameEnt *plim = xmalloc(parents * sizeof *plim * 2);
            for (size_t nd = 0; nd < parents; ++nd) {
                size_t lo = nd * FANOUT, hi = lo + FANOUT < n_nodes ? lo + FANOUT : n_nodes;
                pobj[nd] = pdf_open_next_object(w);
                put(&w->out, "<< /Kids [");
                for (size_t k = lo; k < hi; ++k) {
                    put_ref(&w->out, node_obj[k]);
                    put(&w->out, " ");
                }
                put(&w->out, "] /Limits [(");
                strbuf_append_bytes(&w->out, lim[2 * lo].key, lim[2 * lo].klen);
                put(&w->out, ") (");
                strbuf_append_bytes(&w->out, lim[2 * (hi - 1) + 1].key, lim[2 * (hi - 1) + 1].klen);
                put(&w->out, ")] >>\nendobj\n");
                plim[2 * nd] = lim[2 * lo]; plim[2 * nd + 1] = lim[2 * (hi - 1) + 1];
            }
            free(node_obj); free(lim);
            node_obj = pobj; lim = plim; n_nodes = parents;
        }
        names_root = node_obj[0];
        free(node_obj); free(lim);
        if (names_root != w->nx) {
            tex_fatal(s, "This can't happen (name tree root)");
        }
        size_t count = w->nx - tree_first + 1;
        size_t *tnums = xmalloc(count * sizeof *tnums);
        bool *tseq = xmalloc(count * sizeof *tseq);
        for (size_t k = 0; k < count; ++k) {
            tnums[k] = tree_first + k;
            tseq[k] = true;
        }
        obj_block_keep(w, &p->cache->name_tree, tree_out, tree_pos, tnums, tseq, count, &key);
        free(tnums);
        free(tseq);
    }
    strbuf_free(&key);
    free(names);
    /* the catalog */
    pdf_begin_obj_num(w, catalog_num);
    strbuf_printf(&w->out, "<<\n/Type /Catalog\n/Pages %zu 0 R\n", pages_num);
    if (outline_root) strbuf_printf(&w->out, "/Outlines %zu 0 R\n", outline_root);
    bool user_names = false;
    for (size_t i = 0; i < p->count; ++i) if (p->items[i]->kind == PI_NAMES) user_names = true;
    if (names_root || user_names) {
        put(&w->out, "/Names <<");
        if (names_root) strbuf_printf(&w->out, " /Dests %zu 0 R", names_root);
        for (size_t i = 0; i < p->count; ++i)
            if (p->items[i]->kind == PI_NAMES) { put(&w->out, " "); strbuf_append_bytes(&w->out, p->items[i]->text, p->items[i]->ntext); }
        put(&w->out, " >>\n");
    }
    for (size_t i = 0; i < p->count; ++i)
        if (p->items[i]->kind == PI_CATALOG) { strbuf_append_bytes(&w->out, p->items[i]->text, p->items[i]->ntext); put(&w->out, "\n"); }
    put(&w->out, ">>\nendobj\n");
    free(ol);
    free(shown);
    free(outlines);
    (void)R;
}

/* ---- the fonts of a file ----
 *
 * What goes into the font objects depends on every page of the build, so it is worked out first, from the pages being written
 * (never from what an earlier build used): for each TFM name the character codes shown in it, for each font program (the
 * pdfTeX name of a font and its slant and extension: TFM names that map to the same program share it) the glyphs those
 * characters mean, and for each .enc file the characters of all the fonts that name it. A font block is cached under all of
 * that, so that it is serialised and deflated again only when something it contains has changed. */
typedef struct {
    int first;                      /* the index in font_order of the first TeX font that has this TFM name */
    size_t pf_index;                /* its entry among the PdfFont */
    size_t group;                   /* its font program */
    bool owner;                     /* the first of its group: the block holds the descriptor and the program as well */
    uint8_t chars[32];              /* the character codes of this TFM name that some page shows */
    uint8_t enc_chars[32];          /* the same, over every font that names the same .enc file (zeros when there is none) */
    size_t obj;                     /* the first object number of its block */
    size_t desc_obj;                /* the object number of the descriptor (of the owner of the group) */
    size_t tu_obj;                  /* the object number of its ToUnicode CMap, or 0 when \pdfgentounicode is not above zero */
    size_t objects;                 /* 3 for an owner (dictionary, descriptor, program), 1 for the others */
    long hit;                       /* the cache entry that serves it, or -1 */
    T1Subset program;               /* a miss of an owner: the program to deflate (a subset, or the whole file) */
    const uint8_t *attr;            /* the \pdffontattr text its dictionary ends with (font_attrs_resolve), attr_length bytes */
    size_t attr_length;
    bool no_tounicode;              /* \pdfnobuiltintounicode of its TeX font: no ToUnicode CMap of pdfTeX's own */
    bool figure;                    /* a program only included figures use: its block holds the descriptor and the program alone
                                     * (first is -1, objects 2, desc_obj obj) */
} FontPlan;

typedef struct {
    size_t owner;                   /* index of the first plan of the group */
    bool subset;
    char tag[T1_TAG_LENGTH + 1];
    uint8_t *names;                 /* the names of the glyphs used, sorted, each ended by a NUL */
    size_t names_length;
    const char **list;              /* the same, as strings into `names` */
    size_t name_count;
    bool all_glyphs;                /* an included figure's font without a /CharSet: every glyph is kept (pdfTeX's all_glyphs) */
} FontGroup;

typedef struct {
    FontPlan *plans;
    size_t plan_count;
    FontGroup *groups;
    size_t group_count;
    size_t *plan_of;                /* the plan of each entry of font_order */
} FontsPlan;

static void fonts_plan_free(FontsPlan *fp) {
    for (size_t i = 0; i < fp->plan_count; ++i) {
        free(fp->plans[i].program.data);
        free(fp->plans[i].program.charset);
    }
    for (size_t g = 0; g < fp->group_count; ++g) {
        free(fp->groups[g].names);
        free(fp->groups[g].list);
    }
    free(fp->plans);
    free(fp->groups);
    free(fp->plan_of);
    memset(fp, 0, sizeof *fp);
}

/* ---- the fonts of included PDF figures that pdfTeX replaces (copyFont, epdf.c) ----
 * The import records each candidate (pdfimport.c, figure_fonts). When the map has an entry with a font file for its PostScript name
 * (figure_font_map), pdfTeX gives the figure's font dictionary the descriptor of that program (shared with the TeX fonts of the
 * program), a /BaseFont naming the program's subset, and an /Encoding with the /Differences of the encoding xpdf finds for the font;
 * the glyphs of the figure's /CharSet join the subset, and without a /CharSet (or with a map line that embeds the font whole) the
 * whole program is embedded. The figure's own descriptor is replaced by pdfTeX's wherever the page refers to it, so its font file is
 * not copied unless something else refers to it. */

static void figure_fonts_free(FigureFonts *figs) {
    for (size_t f = 0; f < figs->count; ++f) {
        FigureFont *font = &figs->fonts[f];
        free(font->base_font);
        for (size_t k = 0; k < font->charset_count; ++k) {
            free(font->charset[k]);
        }
        free(font->charset);
        free(font->encoding);
        free(font->new_base_font);
    }
    free(figs->fonts);
    memset(figs, 0, sizeof *figs);
}

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t at;
    bool ok;
} RecordReader;

static size_t record_read_u32(RecordReader *r) {
    if (r->length - r->at < 4) {
        r->ok = false;
        r->at = r->length;
        return 0;
    }
    size_t n = 0;
    for (int k = 0; k < 4; ++k) {
        n |= (size_t)r->data[r->at + (size_t)k] << (8 * k);
    }
    r->at += 4;
    return n;
}

static uint8_t record_read_u8(RecordReader *r) {
    if (r->at >= r->length) {
        r->ok = false;
        return 0;
    }
    uint8_t v = r->data[r->at];
    r->at += 1;
    return v;
}

static const uint8_t *record_read_bytes(RecordReader *r, size_t *length) {
    size_t n = record_read_u32(r);
    *length = 0;
    if (!r->ok || r->length - r->at < n) {
        r->ok = false;
        r->at = r->length;
        return NULL;
    }
    const uint8_t *data = r->data + r->at;
    r->at += n;
    *length = n;
    return data;
}

static char *bytes_string(const uint8_t *data, size_t length) {
    char *out = xmalloc(length + 1);
    if (length > 0) {
        memcpy(out, data, length);
    }
    out[length] = 0;
    return out;
}

static bool charset_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/* epdf_mark_glyphs: the names of a /CharSet string ("/a/b /c"); the first character is taken for a slash */
static void charset_split(const uint8_t *data, size_t length, FigureFont *font) {
    char *copy = bytes_string(data, length);
    char *charset = copy;
    while (charset_space(*charset)) {
        charset += 1;
    }
    size_t total = strlen(charset);
    char *end = charset + total;
    font->charset = xcalloc(total + 1, sizeof *font->charset);
    font->charset_count = 0;
    if (total > 0) {
        char *p = NULL;
        for (char *s = charset + 1; s < end; s = p + 1) {
            p = s;
            while (*p != 0 && *p != '/' && !charset_space(*p)) {
                p += 1;
            }
            if (charset_space(*p)) {
                *p = 0;
                p += 1;
                while (charset_space(*p)) {
                    p += 1;
                }
            }
            *p = 0;
            if (*s != 0) {
                font->charset[font->charset_count] = xstrdup(s);
                font->charset_count += 1;
            }
        }
    }
    free(copy);
}

/* The records of the images written (emit), each looked up in the map. A record that does not read is a damaged item. */
static void figure_fonts_collect(TexState *s, struct PdfState *p, const bool *emit, FigureFonts *figs) {
    memset(figs, 0, sizeof *figs);
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_XIMAGE || !emit[i] || it->count[8] <= 0) {
            continue;
        }
        if (it->count[7] < 0 || (size_t)it->count[7] > it->ntext || (size_t)it->count[8] > it->ntext - (size_t)it->count[7]) {
            tex_fatal(s, "This can't happen (the font records of an image)");
        }
        RecordReader r = {it->text + it->count[7], (size_t)it->count[8], 0, true};
        size_t count = record_read_u32(&r);
        for (size_t k = 0; k < count && r.ok; ++k) {
            FigureFont font;
            memset(&font, 0, sizeof font);
            font.item = i;
            font.font_local = record_read_u32(&r);
            font.desc_local = record_read_u32(&r);
            size_t length = 0;
            const uint8_t *data = record_read_bytes(&r, &length);
            if (!r.ok) {
                break;
            }
            font.base_font = bytes_string(data, length);
            font.has_charset = record_read_u8(&r) != 0;
            data = record_read_bytes(&r, &length);
            if (!r.ok) {
                free(font.base_font);
                break;
            }
            charset_split(data, length, &font);
            size_t codes = record_read_u32(&r);
            StrBuf encoding = {0};
            put(&encoding, "/Encoding <<\n/Type /Encoding\n/Differences [");
            int previous = -2;
            for (size_t c = 0; c < codes && r.ok; ++c) {
                int code = record_read_u8(&r);
                const uint8_t *name = record_read_bytes(&r, &length);
                if (!r.ok) {
                    break;
                }
                /* epdf_write_enc: "0/a /b 5/c" */
                if (code == previous + 1) {
                    put(&encoding, " /");
                } else if (previous == -2) {
                    strbuf_printf(&encoding, "%d/", code);
                } else {
                    strbuf_printf(&encoding, " %d/", code);
                }
                strbuf_append_bytes(&encoding, name, length);
                previous = code;
            }
            put(&encoding, "]\n>>\n");
            strbuf_append(&encoding, 0);
            font.encoding = (char *)encoding.data;
            font.body = record_read_bytes(&r, &font.body_length);
            size_t locals = (size_t)it->count[0];
            if (!r.ok || font.font_local < 1 || font.font_local > locals || font.desc_local < 1 || font.desc_local > locals) {
                r.ok = false;
            }
            if (r.ok) {
                font.pf_index = figure_font_map(s, p, font.base_font);
            }
            figs->fonts = xgrow(figs->fonts, &figs->capacity, figs->count + 1, sizeof *figs->fonts, 8);
            figs->fonts[figs->count] = font;
            figs->count += 1;
        }
        if (!r.ok || r.at != r.length) {
            tex_fatal(s, "This can't happen (the font records of an image are damaged)");
        }
    }
}

static int string_pointer_compare(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* The glyph a character code of a TFM name means: its .enc file's name, or else the program's own encoding's. */
static const char *char_glyph_name(const PdfFont *pf, int code) {
    const char *name = NULL;
    if (pf->has_enc) {
        name = pf->enc_names[code];
    } else {
        name = pf->builtin_names[code];
    }
    if (name == NULL) {
        return NULL;
    }
    if (strcmp(name, ".notdef") == 0) {
        return NULL;
    }
    return name;
}

static bool char_bit(const uint8_t chars[32], int code) {
    return (chars[code / 8] & (1u << (code % 8))) != 0;
}

/* The program of a font that is embedded whole: the segments of the .pfb without their headers, /FontMatrix rewritten for a
 * slanted or extended font. */
static bool full_program(const PdfFont *pf, T1Subset *out, char *error, size_t error_cap) {
    StrBuf prog = {0};
    size_t len[3] = {0, 0, 0};
    for (size_t pos = 0, part = 0; pos + 6 <= pf->program_len && pf->program[pos] == 0x80 && pf->program[pos + 1] != 3; ++part) {
        const uint8_t *q = pf->program + pos;
        size_t n = (size_t)q[2] | (size_t)q[3] << 8 | (size_t)q[4] << 16 | (size_t)q[5] << 24;
        if (n > pf->program_len - pos - 6) {
            break;
        }
        strbuf_append_bytes(&prog, q + 6, n);
        if (part < 2) {
            len[part] += n;
        } else {
            len[2] += n;
        }
        pos += n + 6;
    }
    if (pf->slant != 0 || pf->extend != 1.0) {
        /* SlantFont and ExtendFont change the FontMatrix in the clear-text part of the program */
        const char *fm = NULL;
        for (size_t k = 0; k + 11 < len[0]; ++k) {
            if (!memcmp(prog.data + k, "/FontMatrix", 11)) {
                fm = (const char *)prog.data + k;
                break;
            }
        }
        const char *open = NULL;
        if (fm != NULL) {
            open = memchr(fm, '[', (size_t)((const char *)prog.data + len[0] - fm));
        }
        const char *close = NULL;
        if (open != NULL) {
            close = memchr(open, ']', (size_t)((const char *)prog.data + len[0] - open));
        }
        if (close == NULL) {
            strbuf_free(&prog);
            snprintf(error, error_cap, "font file %s: no /FontMatrix in the font program of %s", pf->pfb_name, pf->tfm);
            return false;
        }
        char matrix[160];
        snprintf(matrix, sizeof matrix, "[%g 0 %g 0.001 0 0]", 0.001 * pf->extend, 0.001 * pf->slant);
        StrBuf np = {0};
        strbuf_append_bytes(&np, prog.data, (size_t)((const uint8_t *)open - prog.data));
        put(&np, matrix);
        strbuf_append_bytes(&np, (const uint8_t *)close + 1, prog.length - (size_t)((const uint8_t *)close + 1 - prog.data));
        len[0] = len[0] + strlen(matrix) - (size_t)(close + 1 - open);
        strbuf_free(&prog);
        prog = np;
    }
    out->data = prog.data;
    out->length = prog.length;
    out->length1 = len[0];
    out->length2 = len[1];
    out->length3 = len[2];
    return true;
}

static bool font_entry_matches(const struct PdfState *p, const FontEnt *e, const FontPlan *plan, const FontGroup *group, long tfont,
                               int level) {
    if (strcmp(e->tfm, p->fonts[plan->pf_index].tfm) != 0 || e->level != level || e->tfont != tfont || e->obj != plan->obj || e->desc_obj != plan->desc_obj ||
        e->tu_obj != plan->tu_obj) {
        return false;
    }
    if (e->owner != plan->owner || e->subset != group->subset || e->all_glyphs != group->all_glyphs || strcmp(e->tag, group->tag) != 0) {
        return false;
    }
    if (memcmp(e->chars, plan->chars, sizeof e->chars) != 0 || memcmp(e->enc_chars, plan->enc_chars, sizeof e->enc_chars) != 0) {
        return false;
    }
    if (e->attr_length != plan->attr_length) {
        return false;
    }
    if (plan->attr_length > 0 && memcmp(e->attr, plan->attr, plan->attr_length) != 0) {
        return false;
    }
    size_t names_length = 0;
    if (plan->owner) {
        names_length = group->names_length;
    }
    if (e->names_length != names_length) {
        return false;
    }
    if (names_length > 0 && memcmp(e->names, group->names, names_length) != 0) {
        return false;
    }
    return true;
}

/* A font written as a Type 3 font from its PK file (FX_PDF_PK). */
static bool font_is_pk(TexState *s, long font) {
    return cell_peek(s, FONTEXP_CELL(font_root(s, font), FX_PDF_PK)) != 0;
}

/* A native font (XeTeX's): its objects are made by pdfotf.c */
static bool font_is_native_pdf(const TexState *s, long font) {
    return font_of(s, font_root(s, font))->ot != NULL;
}

/* A font whose objects are made here whole each time the file is written (PkPlan): a bitmap font or a native one */
static bool font_own_objects(TexState *s, long font) {
    return font_is_pk(s, font) || font_is_native_pdf(s, font);
}

/* The native font i of the file and those that share its objects (font_share), the glyph ids their pages and written forms show */
static uint8_t *native_glyphs_used(struct PdfState *p, const bool *emit, const int *font_num, const int *font_share, int i) {
    uint8_t *used = xcalloc(OTF_GLYPH_BITS, 1);
    for (size_t j = 0; j < p->count; ++j) {
        const PdfItem *it = p->items[j];
        if (it->kind != PI_PAGE && !(it->kind == PI_XFORM && emit[j])) {
            continue;
        }
        for (size_t k = 0; k < it->nfonts; ++k) {
            int number = font_num[it->fonts[k]] - 1;
            if (number != i && font_share[number] != i) {
                continue;
            }
            for (int b = 0; b < 32; ++b) {
                used[b] |= it->font_chars[k * 32 + (size_t)b];
            }
        }
        for (size_t g = 0; g < it->nfont_glyphs; ++g) {
            size_t k = (size_t)(it->font_glyphs[g] / 65536);
            uint32_t gid = (uint32_t)(it->font_glyphs[g] % 65536);
            int number = font_num[it->fonts[k]] - 1;
            if (number != i && font_share[number] != i) {
                continue;
            }
            used[gid / 8] |= (uint8_t)(1u << (gid % 8));
        }
    }
    return used;
}

/* ---- \pdffontattr and \pdfnobuiltintounicode (PI_FONTATTR items) ----
 * pdfTeX keeps for every TeX font the attributes last given and whether \pdfnobuiltintounicode was used. As it writes the fonts
 * ("Output fonts definition") it gives the font that owns a font object (the first used of its TFM name) the attributes of the
 * first other font of that object, by font number, that has some, when it has none itself; one with other attributes than the
 * owner's is a warning (font_attrs_resolve). The owner's attributes then end its dictionary, and its switch leaves out pdfTeX's
 * ToUnicode CMap. */
typedef struct {
    const PdfItem **attr;           /* per TeX font: the last \pdffontattr item, or NULL */
    bool *nobuiltin;                /* per TeX font: \pdfnobuiltintounicode was given */
    size_t nfonts;
    bool any;                       /* some font has attributes or the switch */
} FontAttrs;

static void font_attrs_collect(const TexState *s, const struct PdfState *p, FontAttrs *a) {
    a->nfonts = s->nfonts;
    a->attr = xcalloc(s->nfonts + 1, sizeof *a->attr);
    a->nobuiltin = xcalloc(s->nfonts + 1, sizeof *a->nobuiltin);
    a->any = false;
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_FONTATTR) {
            continue;
        }
        if (it->num <= 0 || (size_t)it->num >= s->nfonts) {
            tex_fatal((TexState *)s, "This can't happen (font of \\pdffontattr)");
        }
        if (it->flags == 1) {
            a->nobuiltin[it->num] = true;
        } else {
            a->attr[it->num] = it;
        }
        a->any = true;
    }
}

static void font_attrs_free(FontAttrs *a) {
    free(a->attr);
    free(a->nobuiltin);
    memset(a, 0, sizeof *a);
}

static bool font_attr_text(const FontAttrs *a, long font, const uint8_t **text, size_t *length) {
    *text = NULL;
    *length = 0;
    if (font <= 0 || (size_t)font >= a->nfonts || a->attr[font] == NULL || a->attr[font]->ntext == 0) {
        return false;
    }
    *text = a->attr[font]->text;
    *length = a->attr[font]->ntext;
    return true;
}

/* The attributes of the font object owned by TeX font `owner` (a root the file shows, font_num nonzero; `scalable`: not a bitmap
 * font, so that the other fonts of its TFM name share the object): *text and *length, NULL and 0 for none. The fonts whose
 * attributes differ from the owner's go into conflicts[] (room for a->nfonts), *nconflicts of them in pdfTeX's order, when
 * conflicts is not NULL. A font takes part when the file uses it: it is a root the file shows (font_num), or an expanded, copied
 * or letterspaced instance of one. */
static void font_attrs_resolve(const TexState *s, const FontAttrs *a, long owner, bool scalable, const int *font_num, const uint8_t **text,
                               size_t *length, long *conflicts, size_t *nconflicts) {
    font_attr_text(a, owner, text, length);
    if (nconflicts != NULL) {
        *nconflicts = 0;
    }
    if (!scalable || !a->any) {
        return;
    }
    const char *name = font_of(s, owner)->name;
    for (size_t k = 1; k < a->nfonts; ++k) {
        if ((long)k == owner) {
            continue;
        }
        const uint8_t *other = NULL;
        size_t other_length = 0;
        if (!font_attr_text(a, (long)k, &other, &other_length)) {
            continue;
        }
        long root = font_root(s, (long)k);
        if (font_num[root] == 0) {
            continue;
        }
        if (strcmp(font_of(s, (long)k)->name, name) != 0) {
            continue;
        }
        if (*text == NULL) {
            *text = other;
            *length = other_length;
            continue;
        }
        if (other_length == *length && memcmp(other, *text, other_length) == 0) {
            continue;
        }
        if (conflicts != NULL) {
            conflicts[*nconflicts] = (long)k;
            *nconflicts += 1;
        }
    }
}

static bool font_attrs_nobuiltin(const FontAttrs *a, long font) {
    if (font <= 0 || (size_t)font >= a->nfonts) {
        return false;
    }
    return a->nobuiltin[font];
}

/* A bitmap font of the file: pdfTeX gives every one an object of its own (it is not scalable, so no other font shares it), made
 * here whole each time the file is written (writet3.c). */
typedef struct {
    size_t first_object;
    size_t objects;
    StrBuf body;                /* the objects */
    size_t *offsets;            /* where each begins in body */
} PkPlan;

/* The objects of native font f into plan->body and plan->offsets: those of the cache entry with the same identity (OtfEnt), else
 * made by otf_font_write and kept. */
static bool otf_objects(TexState *s, struct PdfCache *cache, long f, const uint8_t *used, size_t first_object, int level,
                        PkPlan *plan, char *error, size_t error_cap) {
    const Font *tf = font_of(s, f);
    uint32_t blob = otfont_blob(tf->ot);
    int index = otfont_index(tf->ot);
    for (size_t i = 0; i < cache->notfs; ++i) {
        OtfEnt *e = &cache->otfs[i];
        if (e->blob != blob || e->index != index || e->first_object != first_object || e->level != level) {
            continue;
        }
        if (strcmp(e->name, tf->name) != 0 || memcmp(e->glyphs, used, OTF_GLYPH_BITS) != 0) {
            continue;
        }
        strbuf_append_bytes(&plan->body, e->body, e->len);
        for (size_t k = 0; k < OTF_OBJECTS; ++k) {
            plan->offsets[k] = e->offsets[k];
        }
        e->used = true;
        return true;
    }
    if (!otf_font_write(s, f, used, first_object, level, &plan->body, plan->offsets, error, error_cap)) {
        return false;
    }
    cache->otfs = xgrow(cache->otfs, &cache->otfcap, cache->notfs + 1, sizeof *cache->otfs, 8);
    OtfEnt *e = &cache->otfs[cache->notfs];
    memset(e, 0, sizeof *e);
    e->blob = blob;
    e->index = index;
    e->name = xstrdup(tf->name);
    e->glyphs = bytes_copy(used, OTF_GLYPH_BITS);
    e->first_object = first_object;
    e->level = level;
    e->body = bytes_copy((const uint8_t *)plan->body.data, plan->body.length);
    e->len = plan->body.length;
    for (size_t k = 0; k < OTF_OBJECTS; ++k) {
        e->offsets[k] = plan->offsets[k];
    }
    e->used = true;
    cache->notfs += 1;
    return true;
}

/* The bitmap and native fonts of the file, numbered from *next_object (the entries of font_order that are not, left zero; a native
 * font that shares another's objects too). */
static bool pk_plans_make(TexState *s, struct PdfState *p, int level, int digits, const bool *emit, const int *font_num, int nfont,
                          const long *font_order, const int *font_share, const FontAttrs *attrs, size_t *next_object,
                          PkPlan *plans, char *error,
                          size_t error_cap) {
    for (int i = 0; i < nfont; ++i) {
        if (font_is_native_pdf(s, font_order[i])) {
            if (font_share[i] >= 0) {
                continue;
            }
            uint8_t *used = native_glyphs_used(p, emit, font_num, font_share, i);
            PkPlan *plan = &plans[i];
            plan->first_object = *next_object;
            plan->objects = OTF_OBJECTS;
            plan->offsets = xcalloc(OTF_OBJECTS + 1, sizeof *plan->offsets);
            bool written = otf_objects(s, cache_of(s), font_root(s, font_order[i]), used, *next_object, level, plan, error, error_cap);
            free(used);
            if (!written) {
                return false;
            }
            *next_object += OTF_OBJECTS;
            continue;
        }
        if (!font_is_pk(s, font_order[i])) {
            continue;
        }
        long root = font_root(s, font_order[i]);
        const Font *tf = font_of(s, root);
        long dpi = (long)cell_peek(s, FONTEXP_CELL(root, FX_PDF_PK));
        PkType3 *t3 = xcalloc(1, sizeof *t3);
        /* the file the first page that showed the font found; looked for again only when this process does not hold it (a loaded
         * session) */
        bool have = pk_table_find(p->pk_table, tf->name, dpi, &t3->pk, &t3->pk_length);
        if (!have) {
            have = pdf_font_pk(s, root, dpi, &t3->pk, &t3->pk_length);
        }
        if (!have) {
            free(t3);
            snprintf(error, error_cap, "Font %s at %ld not found", tf->name, dpi);
            return false;
        }
        for (size_t j = 0; j < p->count; ++j) {
            const PdfItem *it = p->items[j];
            if (it->kind != PI_PAGE && !(it->kind == PI_XFORM && emit[j])) {
                continue;
            }
            for (size_t k = 0; k < it->nfonts; ++k) {
                if (font_num[it->fonts[k]] != i + 1) {
                    continue;
                }
                for (int b = 0; b < 32; ++b) {
                    t3->chars[b] |= it->font_chars[k * 32 + (size_t)b];
                }
            }
        }
        t3->bc = tf->bc;
        t3->ec = tf->ec;
        for (int c = 0; c < 256; ++c) {
            const CharInfo *info = font_info_of(tf, c);
            if (info != NULL && info->exists) {
                t3->width_sp[c] = info->wd;
            }
        }
        /* pdfTeX's pdf_font_size: the size as the 6 decimals of bp written in Tf stand for it (pdf_use_font) */
        int64_t written_sp = 0;
        pdf_written_size(tf, &written_sp);
        t3->size_sp = written_sp;
        t3->resolution = pk_resolution_peek(s);
        t3->digits = digits;
        t3->level = level;
        t3->name_number = i + 1;
        t3->first_object = *next_object;
        font_attrs_resolve(s, attrs, root, false, font_num, &t3->attr, &t3->attr_length, NULL, NULL);
        PkPlan *plan = &plans[i];
        if (!pk_type3_objects(t3, &plan->objects, error, error_cap)) {
            free(t3);
            return false;
        }
        plan->first_object = *next_object;
        plan->offsets = xcalloc(plan->objects + 1, sizeof *plan->offsets);
        if (!pk_type3_write(t3, &plan->body, plan->offsets, error, error_cap)) {
            free(t3);
            return false;
        }
        *next_object += plan->objects;
        free(t3);
    }
    return true;
}

static void pk_plans_free(PkPlan *plans, int nfont) {
    for (int i = 0; i < nfont; ++i) {
        strbuf_free(&plans[i].body);
        free(plans[i].offsets);
    }
    free(plans);
}

/* Works out the fonts of the file (see above), numbers their objects from *next_object, and finds the cache entries that
 * already serve them. Of the others, the owner of a group gets the program made here, so that a font that cannot be read is
 * an error before anything of the file has been built. */
static bool fonts_plan(TexState *s, struct PdfState *p, struct PdfCache *cache, int level, bool tounicode, const bool *emit, const int *font_num, int nfont,
                       const long *font_order, const int *font_share, const FontAttrs *attrs, FigureFonts *figs, size_t *next_object,
                       FontsPlan *fp, char *error, size_t error_cap) {
    fp->plan_of = xcalloc((size_t)nfont + 1, sizeof *fp->plan_of);
    for (int i = 0; i < nfont; ++i) {
        if (font_own_objects(s, font_order[i])) {
            fp->plan_of[i] = SIZE_MAX;              /* a bitmap or native font (PkPlan) */
        } else if (font_share[i] >= 0) {
            fp->plan_of[i] = fp->plan_of[font_share[i]];
        } else {
            fp->plan_of[i] = fp->plan_count;
            fp->plan_count += 1;
        }
    }
    fp->plans = xcalloc(fp->plan_count + figs->count + 1, sizeof *fp->plans);
    for (int i = 0; i < nfont; ++i) {
        if (font_share[i] >= 0 || fp->plan_of[i] == SIZE_MAX) {
            continue;
        }
        FontPlan *plan = &fp->plans[fp->plan_of[i]];
        const Font *tf = font_of(s, font_order[i]);
        PdfFont *pf = font_lookup(s, tf->name);
        if (!pf->ok) {
            /* No font program (pdf_font_check). The document's file never gets here: the font error (PS_BADFONT) ends the job
             * first, as in pdfTeX. A page file is made while the pass runs, before that error, and is not written. */
            snprintf(error, error_cap, "font %s: %s", tf->name, pf->why);
            return false;
        }
        plan->first = i;
        plan->pf_index = (size_t)(pf - p->fonts);
        plan->hit = -1;
        font_attrs_resolve(s, attrs, font_order[i], true, font_num, &plan->attr, &plan->attr_length, NULL, NULL);
        plan->no_tounicode = font_attrs_nobuiltin(attrs, font_order[i]);
    }
    /* the character codes of each TFM name, over the pages and the forms that are written */
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE && !(it->kind == PI_XFORM && emit[i])) {
            continue;
        }
        for (size_t k = 0; k < it->nfonts; ++k) {
            int number = font_num[it->fonts[k]];
            if (fp->plan_of[number - 1] == SIZE_MAX) {
                continue;
            }
            FontPlan *plan = &fp->plans[fp->plan_of[number - 1]];
            /* (or-ed eight bytes at a time: this runs for every font of every page of the file) */
            for (int b = 0; b < 32; b += 8) {
                uint64_t have = 0;
                uint64_t shown = 0;
                memcpy(&have, plan->chars + b, 8);
                memcpy(&shown, it->font_chars + k * 32 + (size_t)b, 8);
                have |= shown;
                memcpy(plan->chars + b, &have, 8);
            }
        }
    }
    /* the fonts that share a program */
    fp->groups = xcalloc(fp->plan_count + figs->count + 1, sizeof *fp->groups);
    for (size_t i = 0; i < fp->plan_count; ++i) {
        FontPlan *plan = &fp->plans[i];
        const PdfFont *pf = &p->fonts[plan->pf_index];
        size_t g = 0;
        for (; g < fp->group_count; ++g) {
            const PdfFont *owner_font = &p->fonts[fp->plans[fp->groups[g].owner].pf_index];
            if (strcmp(owner_font->psname, pf->psname) == 0) {
                break;
            }
        }
        if (g == fp->group_count) {
            fp->groups[g].owner = i;
            fp->groups[g].subset = !pf->full;
            fp->group_count += 1;
            plan->owner = true;
        }
        plan->group = g;
    }
    /* the fonts of included figures that pdfTeX replaces: the group of their program (a block of its own when no TeX font uses it),
     * all of its glyphs when the figure's font has no /CharSet or its map line embeds the font whole */
    for (size_t f = 0; f < figs->count; ++f) {
        FigureFont *font = &figs->fonts[f];
        if (font->pf_index == SIZE_MAX) {
            continue;
        }
        const PdfFont *pf = &p->fonts[font->pf_index];
        size_t g = 0;
        for (; g < fp->group_count; ++g) {
            const PdfFont *owner_font = &p->fonts[fp->plans[fp->groups[g].owner].pf_index];
            if (strcmp(owner_font->psname, pf->psname) == 0) {
                break;
            }
        }
        if (g == fp->group_count) {
            size_t i = fp->plan_count;
            fp->plan_count += 1;
            FontPlan *plan = &fp->plans[i];
            memset(plan, 0, sizeof *plan);
            plan->first = -1;
            plan->pf_index = font->pf_index;
            plan->hit = -1;
            plan->owner = true;
            plan->figure = true;
            plan->no_tounicode = true;
            plan->group = g;
            fp->groups[g].owner = i;
            fp->groups[g].subset = !pf->full;
            fp->group_count += 1;
        }
        font->group = g;
        if (!font->has_charset || pf->full) {
            fp->groups[g].all_glyphs = true;
        }
    }
    /* the glyphs of each program, and its tag */
    for (size_t g = 0; g < fp->group_count; ++g) {
        FontGroup *group = &fp->groups[g];
        if (!group->subset) {
            continue;
        }
        size_t capacity = 0;
        for (size_t i = 0; i < fp->plan_count; ++i) {
            if (fp->plans[i].group == g) {
                capacity += 256;
            }
        }
        for (size_t f = 0; f < figs->count; ++f) {
            if (figs->fonts[f].pf_index != SIZE_MAX && figs->fonts[f].group == g) {
                capacity += figs->fonts[f].charset_count;
            }
        }
        const char **names = xmalloc((capacity + 1) * sizeof *names);
        size_t count = 0;
        for (size_t i = 0; i < fp->plan_count; ++i) {
            const FontPlan *plan = &fp->plans[i];
            if (plan->group != g) {
                continue;
            }
            const PdfFont *pf = &p->fonts[plan->pf_index];
            for (int c = 0; c < 256; ++c) {
                if (!char_bit(plan->chars, c)) {
                    continue;
                }
                const char *name = char_glyph_name(pf, c);
                if (name != NULL) {
                    names[count] = name;
                    count += 1;
                }
            }
        }
        for (size_t f = 0; f < figs->count; ++f) {
            const FigureFont *font = &figs->fonts[f];
            if (font->pf_index == SIZE_MAX || font->group != g || !font->has_charset) {
                continue;
            }
            for (size_t k = 0; k < font->charset_count; ++k) {
                names[count] = font->charset[k];
                count += 1;
            }
        }
        qsort(names, count, sizeof *names, string_pointer_compare);
        size_t unique = 0;
        size_t blob_length = 0;
        for (size_t k = 0; k < count; ++k) {
            if (unique > 0 && strcmp(names[unique - 1], names[k]) == 0) {
                continue;
            }
            names[unique] = names[k];
            unique += 1;
            blob_length += strlen(names[k]) + 1;
        }
        group->names = xmalloc(blob_length + 1);
        group->list = xmalloc((unique + 1) * sizeof *group->list);
        size_t at = 0;
        for (size_t k = 0; k < unique; ++k) {
            size_t n = strlen(names[k]) + 1;
            memcpy(group->names + at, names[k], n);
            group->list[k] = (const char *)group->names + at;
            at += n;
        }
        group->names_length = blob_length;
        group->name_count = unique;
        free(names);
        const PdfFont *owner_font = &p->fonts[fp->plans[group->owner].pf_index];
        for (int attempt = 0;; ++attempt) {
            t1_subset_tag(group->list, group->name_count, owner_font->psname, attempt, group->tag);
            bool taken = false;
            for (size_t other = 0; other < g; ++other) {
                if (fp->groups[other].subset && strcmp(fp->groups[other].tag, group->tag) == 0) {
                    taken = true;
                }
            }
            if (!taken) {
                break;
            }
        }
    }
    /* the characters of the fonts that name one .enc file, which write one /Differences array between them */
    for (size_t i = 0; i < fp->plan_count; ++i) {
        const PdfFont *pf = &p->fonts[fp->plans[i].pf_index];
        if (!pf->has_enc) {
            continue;
        }
        for (size_t j = 0; j < fp->plan_count; ++j) {
            const PdfFont *other = &p->fonts[fp->plans[j].pf_index];
            if (!other->has_enc || strcmp(other->enc_name, pf->enc_name) != 0) {
                continue;
            }
            for (int b = 0; b < 32; ++b) {
                fp->plans[i].enc_chars[b] |= fp->plans[j].chars[b];
            }
        }
    }
    /* object numbers, then the cache */
    size_t next = *next_object;
    for (size_t i = 0; i < fp->plan_count; ++i) {
        FontPlan *plan = &fp->plans[i];
        plan->obj = next;
        plan->objects = 1;
        if (plan->owner) {
            plan->objects = 3;
        }
        if (plan->figure) {
            plan->objects = 2;
        }
        next += plan->objects;
    }
    for (size_t i = 0; i < fp->plan_count; ++i) {
        FontPlan *plan = &fp->plans[i];
        const FontPlan *owner = &fp->plans[fp->groups[plan->group].owner];
        if (owner->figure) {
            plan->desc_obj = owner->obj;
        } else {
            plan->desc_obj = owner->obj + 1;
        }
    }
    if (tounicode) {
        for (size_t i = 0; i < fp->plan_count; ++i) {
            if (fp->plans[i].no_tounicode) {
                continue;
            }
            fp->plans[i].tu_obj = next;
            next += 1;
        }
    }
    *next_object = next;
    for (size_t i = 0; i < fp->plan_count; ++i) {
        FontPlan *plan = &fp->plans[i];
        const FontGroup *group = &fp->groups[plan->group];
        long tfont = -1;
        if (!plan->figure) {
            tfont = font_order[plan->first];
        }
        for (size_t k = 0; k < cache->nfonts; ++k) {
            if (font_entry_matches(p, &cache->fonts[k], plan, group, tfont, level)) {
                plan->hit = (long)k;
                break;
            }
        }
        if (plan->hit >= 0 || !plan->owner) {
            continue;
        }
        const PdfFont *pf = &p->fonts[plan->pf_index];
        if (pf->full) {
            if (!full_program(pf, &plan->program, error, error_cap)) {
                return false;
            }
            continue;
        }
        T1Request request;
        memset(&request, 0, sizeof request);
        request.file_name = pf->pfb_name;
        request.ps_name = pf->psname;
        memcpy(request.tag, group->tag, sizeof request.tag);
        request.has_matrix = pf->slant != 0 || pf->extend != 1.0;
        request.slant = pf->slant;
        request.extend = pf->extend;
        request.glyphs = group->list;
        request.glyph_count = group->name_count;
        request.all_glyphs = group->all_glyphs;
        if (!t1_subset(pf->program, pf->program_len, &request, &plan->program, error, error_cap)) {
            return false;
        }
    }
    return true;
}

/* The descriptor of a program and the head of its stream (offs[0] and offs[1] get their offsets): at desc_obj and desc_obj + 1. */
static void font_descriptor_serialise(const PdfFont *pf, const FontPlan *plan, const FontGroup *group, const char *base_font, StrBuf *b,
                                      size_t *offs) {
    offs[0] = b->length;
    strbuf_printf(b, "%zu 0 obj\n", plan->desc_obj);
    strbuf_printf(b, "<<\n/Type /FontDescriptor\n/FontName /%s\n/Flags 4\n/FontBBox [%d %d %d %d]\n/ItalicAngle %d", base_font, pf->bbox[0], pf->bbox[1], pf->bbox[2], pf->bbox[3], (int)pf->angle);
    strbuf_printf(b, "\n/Ascent %d\n/Descent %d\n/CapHeight %d\n/StemV 80\n", pf->bbox[3], pf->bbox[1], pf->bbox[3]);
    if (group->subset) {
        /* the glyphs of the subset, those a seac reaches included (t1_subset made the list) */
        put(b, "/CharSet (");
        const char *name = plan->program.charset;
        for (size_t k = 0; k < plan->program.charset_count; ++k) {
            put(b, "/");
            for (const char *q = name; *q != 0; ++q) {
                if (*q == '(' || *q == ')' || *q == '\\') {
                    put(b, "\\");
                }
                strbuf_append(b, (uint8_t)*q);
            }
            name += strlen(name) + 1;
        }
        put(b, ")\n");
    }
    strbuf_printf(b, "/FontFile %zu 0 R\n>>\nendobj\n", plan->desc_obj + 1);
    offs[1] = b->length;
    strbuf_printf(b, "%zu 0 obj\n", plan->desc_obj + 1);
}

/* The block of a font: its dictionary, and for the owner of its group the descriptor and the head of the program stream
 * (the caller adds the stream); the block of a program only included figures use has the descriptor and the program alone.
 * offs[] get the offsets of the objects within the block. */
static void font_block_serialise(TexState *s, struct PdfState *p, const FontsPlan *fp, size_t plan_index, long tfont, StrBuf *b, size_t offs[3]) {
    const FontPlan *plan = &fp->plans[plan_index];
    const FontGroup *group = &fp->groups[plan->group];
    const PdfFont *pf = &p->fonts[plan->pf_index];
    const PdfFont *owner_font = &p->fonts[fp->plans[group->owner].pf_index];
    char *base_font = xmalloc(strlen(owner_font->psname) + T1_TAG_LENGTH + 2);
    if (group->subset) {
        sprintf(base_font, "%s+%s", group->tag, owner_font->psname);
    } else {
        sprintf(base_font, "%s", owner_font->psname);
    }
    int first_char = 0;
    int last_char = 0;
    bool any = false;
    for (int c = 0; c < 256; ++c) {
        if (!char_bit(plan->chars, c)) {
            continue;
        }
        if (!any) {
            first_char = c;
            any = true;
        }
        last_char = c;
    }
    offs[0] = 0;
    offs[1] = 0;
    offs[2] = 0;
    size_t slot = 0;
    if (plan->figure) {
        font_descriptor_serialise(pf, plan, group, base_font, b, offs);
        free(base_font);
        return;
    }
    const Font *tf = font_of(s, tfont);
    offs[slot] = b->length;
    slot += 1;
    strbuf_printf(b, "%zu 0 obj\n", plan->obj);
    strbuf_printf(b, "<<\n/Type /Font\n/Subtype /Type1\n/BaseFont /%s\n/FontDescriptor %zu 0 R\n/FirstChar %d\n/LastChar %d\n/Widths [", base_font, plan->desc_obj, first_char, last_char);
    for (int c = first_char; c <= last_char; ++c) {
        /* one decimal, as the page content writer takes the widths when it works out where a viewer's pen is */
        put_decimal(b, pdf_width_tenths(tf, c), 1);
        put(b, " ");
    }
    put(b, "]\n");
    if (pf->has_enc) {
        /* only the characters that some font with this encoding shows: "2/fi/fl 40/parenleft" */
        put(b, "/Encoding <<\n/Type /Encoding\n/Differences [");
        int previous = -2;
        for (int c = 0; c < 256; ++c) {
            if (!char_bit(plan->enc_chars, c)) {
                continue;
            }
            const char *name = char_glyph_name(pf, c);
            if (name == NULL) {
                continue;
            }
            if (c != previous + 1) {
                if (previous >= 0) {
                    put(b, " ");
                }
                strbuf_printf(b, "%d", c);
            }
            put(b, "/");
            put(b, name);
            previous = c;
        }
        put(b, "]\n>>\n");
    }
    if (plan->tu_obj != 0) {
        strbuf_printf(b, "/ToUnicode %zu 0 R\n", plan->tu_obj);
    }
    if (plan->attr_length > 0) {
        strbuf_append_bytes(b, plan->attr, plan->attr_length);
        put(b, "\n");
    }
    put(b, ">>\nendobj\n");
    if (plan->owner) {
        font_descriptor_serialise(pf, plan, group, base_font, b, offs + slot);
    }
    free(base_font);
}

/* ---- ToUnicode CMaps (tounicode.c) ----
 *
 * With \pdfgentounicode above zero as the job ends, every font dictionary names a CMap that gives each character code of the font
 * the Unicode text of its glyph. The text comes from the glyph table: the format's \pdfglyphtounicode entries, then those of the
 * document (PI_GLYPHUNI items, in the order they were given; a name given again takes the later value). The CMap is made from the
 * font's glyph names and the table alone, so its bytes are cached under the text of the CMap, and the text is not made again when
 * the same names come under the same table (TuEnt.inputs). */

/* The format's entries as an array sorted by name, built once for the map being used. */
static void glyph_format_build(const TexState *s, struct PdfState *p) {
    const uint8_t *source = s->glyph_map.data;
    size_t source_length = s->glyph_map.length;
    if (p->glyph_format_source == source && p->glyph_format_source_length == source_length && (source != NULL || p->glyph_format != NULL)) {
        return;
    }
    free(p->glyph_format);
    p->glyph_format = NULL;
    p->glyph_format_count = 0;
    p->glyph_format_source = source;
    p->glyph_format_source_length = source_length;
    size_t pairs = 0;
    size_t zeros = 0;
    for (size_t k = 0; k < source_length; ++k) {
        if (source[k] == 0) {
            zeros += 1;
        }
    }
    pairs = zeros / 2;
    p->glyph_format = xmalloc((pairs + 1) * sizeof *p->glyph_format);
    size_t at = 0;
    size_t count = 0;
    while (at < source_length && count < pairs) {
        const char *name = (const char *)source + at;
        at += strlen(name) + 1;
        if (at >= source_length) {
            break;
        }
        const char *value = (const char *)source + at;
        at += strlen(value) + 1;
        p->glyph_format[count].name = name;
        p->glyph_format[count].value = value;
        count += 1;
    }
    p->glyph_format_count = glyph_entries_sort_unique(p->glyph_format, count);
}

/* The name that goes into a font's CMap: its TFM name and the name of its .enc file, or "builtin". */
static void tounicode_ordering(const PdfFont *pf, char *out, size_t cap) {
    if (!pf->has_enc) {
        snprintf(out, cap, "%s-builtin", pf->tfm);
        return;
    }
    size_t length = strlen(pf->enc_name);
    if (length > 4 && strcasecmp(pf->enc_name + length - 4, ".enc") == 0) {
        length -= 4;
    }
    snprintf(out, cap, "%s-%.*s", pf->tfm, (int)length, pf->enc_name);
}

/* ---- a page's span: its dictionary and annotation objects ----
 * They are small bytes (part of the /ID's input), made from the page's item and a few numbers of the file. The cache entry of the
 * page keeps the last bytes and the numbers they were made for; when all are the same the bytes are copied and their objects entered
 * in the cross-reference table at their offsets. */
typedef struct {
    size_t cobj, dobj, cont, pages, R;
    int nfont;
    const long *font_order;
    const int *font_num;
    const size_t *font_obj;
    int *mark;                      /* (scratch: a font of the page is marked with its number) */
    size_t pageno;
    bool fault_spankey;             /* NUTEX_FAULT=spankey (looked up once for the file) */
} PageSpanKey;

static bool page_span_matches(const PageEnt *e, const PdfItem *it, const PageSpanKey *key) {
    if (!e->span_valid) {
        return false;
    }
    if (key->fault_spankey) {
        return true;                        /* (fault: the numbers the span was written for are not compared) */
    }
    if (e->span_cobj != key->cobj || e->span_dobj != key->dobj || e->span_cont != key->cont || e->span_pages != key->pages) {
        return false;
    }
    bool reserved = key->dobj <= key->R;
    if (e->span_reserved != reserved) {
        return false;
    }
    if (e->nf != it->nfonts) {
        return false;
    }
    for (size_t k = 0; k < it->nfonts; ++k) {
        int f = key->font_num[it->fonts[k]];
        if (f <= 0 || f > key->nfont) {
            return false;
        }
        size_t obj = key->font_obj[f - 1];
        if (e->span_font_obj[k] != obj) {
            return false;
        }
    }
    return true;
}

/* An object of the span begins here: entered in the table and noted (at its offset from the start of the span). */
static void span_object(TexState *s, Pdf *w, SpanObj **objs, size_t *nobjs, size_t *cap, size_t start, size_t num, bool sequential) {
    size_t at = pdf_pos(w) - start;
    if (sequential) {
        size_t got = pdf_open_next_object(w);
        if (got != num) {
            tex_fatal(s, "This can't happen (span object number)");
        }
    } else {
        pdf_begin_obj_num(w, num);
    }
    *objs = xgrow(*objs, cap, *nobjs + 1, sizeof **objs, 4);
    (*objs)[*nobjs].num = num;
    (*objs)[*nobjs].off = at;
    (*objs)[*nobjs].sequential = sequential;
    *nobjs += 1;
}

static void page_span_write(TexState *s, Pdf *w, PageEnt *e, PdfItem *it, const PageSpanKey *key) {
    size_t start_out = w->out.length;
    size_t start = pdf_pos(w);
    SpanObj *objs = NULL;
    size_t nobjs = 0;
    size_t cap = 0;
    bool reserved = key->dobj <= key->R;
    span_object(s, w, &objs, &nobjs, &cap, start, key->dobj, !reserved);
    put(&w->out, "<<\n/Type /Page\n/Parent ");
    put_uint(&w->out, key->pages, 1);
    put(&w->out, " 0 R\n/MediaBox [0 0 ");
    put_num(&w->out, it->width * BP_PER_SP);
    put(&w->out, " ");
    put_num(&w->out, it->height * BP_PER_SP);
    put(&w->out, "]\n/Contents ");
    put_uint(&w->out, key->cobj, 1);
    put(&w->out, " 0 R\n");
    if (it->attr_len) {
        strbuf_append_bytes(&w->out, it->text + it->attr_off, it->attr_len);
        put(&w->out, "\n");
    }
    /* annotations */
    bool any_annot = false;
    item_ref_ops(it);
    for (size_t q = 0; q < it->nref_ops; ++q) {
        if (PDF_OP(it, it->ref_ops[q])->kind == PO_ANNOT) {
            any_annot = true;
            break;
        }
    }
    if (any_annot) {
        put(&w->out, "/Annots [");
        size_t cont_seen = 0;
        for (size_t q = 0; q < it->nref_ops; ++q) {
            const POp *aop = PDF_OP(it, it->ref_ops[q]);
            if (aop->kind != PO_ANNOT) {
                continue;
            }
            if (aop->font == 0) {
                cont_seen += 1;
                put(&w->out, " ");
                put_ref(&w->out, key->cont + cont_seen);
            } else {
                put(&w->out, " ");
                if (aop->font > 0) {
                    put_ref(&w->out, (size_t)aop->font);
                } else {
                    strbuf_printf(&w->out, "%d 0 R", aop->font);           /* (never made: an annotation's number is positive) */
                }
            }
        }
        put(&w->out, " ]\n");
    }
    if (it->num2 > 0) {
        put(&w->out, "/Group ");                /* (the group of the first image with one that the page shows: ship_image_group) */
        put_ref(&w->out, (size_t)it->num2);
        put(&w->out, "\n");
    }
    put(&w->out, "/Resources <<\n");
    if (it->res_len) {
        strbuf_append_bytes(&w->out, it->text + it->res_off, it->res_len);
        put(&w->out, "\n");
    }
    for (size_t k = 0; k < it->nfonts; ++k) {
        key->mark[it->fonts[k]] = (int)key->pageno;
    }
    bool any_font = false;
    for (int f = 0; f < key->nfont; ++f) {
        if (key->mark[key->font_order[f]] == (int)key->pageno) {
            any_font = true;
        }
    }
    /* (pdfTeX names /Font and /Text only for a page that uses a font) */
    write_procset(&w->out, it, any_font);
    if (any_font) {
        put(&w->out, "/Font <<");
        for (int f = 0; f < key->nfont; ++f) {
            if (key->mark[key->font_order[f]] == (int)key->pageno) {
                put(&w->out, " /F");
                put_uint(&w->out, (size_t)(f + 1), 1);
                put(&w->out, " ");
                put_uint(&w->out, key->font_obj[f], 1);
                put(&w->out, " 0 R");
            }
        }
        put(&w->out, " >>\n");
    }
    write_xobject_resources(&w->out, it);
    write_alpha_resources(s, &w->out, it);
    put(&w->out, ">>\n>>\nendobj\n");
    /* the annotation objects */
    size_t cont_written = 0;
    for (size_t q = 0; q < it->nref_ops; ++q) {
        const POp *op = PDF_OP(it, it->ref_ops[q]);
        if (op->kind != PO_ANNOT) {
            continue;
        }
        if (op->font == 0) {
            cont_written += 1;
            span_object(s, w, &objs, &nobjs, &cap, start, key->cont + cont_written, true);
        } else {
            span_object(s, w, &objs, &nobjs, &cap, start, (size_t)op->font, false);
        }
        put(&w->out, "<<\n/Type /Annot\n");
        const uint8_t *txt = it->text + op->off;
        if (op->mode == 0) {
            strbuf_append_bytes(&w->out, txt, op->len);
            put(&w->out, "\n");
            put_rect(w, it, op);
        } else {
            /* name SOH attr NUL action */
            const uint8_t *soh = memchr(txt, 1, op->len);
            const uint8_t *nul = NULL;
            if (soh != NULL) {
                nul = memchr(soh + 1, 0, op->len - (size_t)(soh - txt) - 1);
            }
            if (nul == NULL) {
                tex_fatal(s, "This can't happen (link text)");
            }
            if (op->mode == 1) {
                put(&w->out, "/Subtype /Link\n");
            }
            if (nul > soh + 1) {
                strbuf_append_bytes(&w->out, soh + 1, (size_t)(nul - soh - 1));
                put(&w->out, "\n");
            }
            put_rect(w, it, op);
            if (op->mode == 1) {
                put(&w->out, "/A ");
            }
            strbuf_append_bytes(&w->out, nul + 1, op->len - (size_t)(nul + 1 - txt));
            put(&w->out, "\n");
        }
        put(&w->out, ">>\nendobj\n");
    }
    /* kept: the bytes, the objects at their offsets, and the numbers they were made for. The bytes go into the file as a blob of
     * the entry, as a copied span does (the old bytes may be a blob of an earlier page of this file: they stay until it is written) */
    pdf_retire(w, e->span);
    e->span = NULL;
    page_span_free(e);
    e->span_len = w->out.length - start_out;
    e->span = bytes_copy(w->out.data + start_out, e->span_len);
    tex_md5(e->span, e->span_len, e->span_digest);
    w->out.length = start_out;
    pdf_blob(w, e->span, e->span_len, e->span_digest);
    e->span_objs = objs;
    e->span_nobjs = nobjs;
    e->span_cobj = key->cobj;
    e->span_dobj = key->dobj;
    e->span_cont = key->cont;
    e->span_pages = key->pages;
    e->span_reserved = reserved;
    e->span_font_obj = xmalloc((it->nfonts + 1) * sizeof *e->span_font_obj);
    for (size_t k = 0; k < it->nfonts; ++k) {
        e->span_font_obj[k] = key->font_obj[key->font_num[it->fonts[k]] - 1];
    }
    e->span_valid = true;
}

/* Writes the page's span, or copies it when it was written for the same numbers; true when it was copied. */
static bool page_span(TexState *s, Pdf *w, PageEnt *e, PdfItem *it, const PageSpanKey *key) {
    /* (put_num reads the page's decimal digits; they are set for every page as when the span is written) */
    num_digits = it->digits;
    if (num_digits < 0) {
        num_digits = 0;
    }
    if (num_digits > 5) {
        num_digits = 5;
    }
    if (!page_span_matches(e, it, key)) {
        page_span_write(s, w, e, it, key);
        w->st->spans_made += 1;
        return false;
    }
    size_t start = pdf_pos(w);
    for (size_t k = 0; k < e->span_nobjs; ++k) {
        const SpanObj *o = &e->span_objs[k];
        pdf_xgrow(w, o->num);
        if (o->sequential) {
            if (w->nx + 1 != o->num) {
                tex_fatal(s, "This can't happen (span object number)");
            }
            w->nx = o->num;
        }
        if (o->num > w->nmax) {
            w->nmax = o->num;
        }
        w->x[o->num - 1].offset = start + o->off;
    }
    pdf_blob(w, e->span, e->span_len, e->span_digest);
    w->st->spans_reused += 1;
    return true;
}

/* The entries of the cross-reference table: "0000012345 00000 n \n" for an object written at offset 12345, a free entry for a number
 * nothing was written for. Each line is 20 bytes, made in place. */
static void xref_entries(StrBuf *x, const XRef *entries, size_t count) {
    static const char free_line[] = "0000000000 65535 f \n";
    /* (two digits at a time) */
    static const char pairs[] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    /* (room for every line at once: the lines are then made in place) */
    size_t need = x->length + 20 * count;
    if (need > x->capacity) {
        x->data = xrealloc(x->data, need);
        x->capacity = need;
    }
    for (size_t i = 0; i < count; ++i) {
        size_t offset = entries[i].offset;
        if (offset == 0) {
            memcpy(x->data + x->length, free_line, 20);
            x->length += 20;
            continue;
        }
        if (offset > 9999999999ull) {
            /* (an offset of more than ten digits is written whole, as "%010zu" would) */
            put_uint(x, offset, 10);
            put(x, " 00000 n \n");
            size_t again = x->length + 20 * (count - i - 1);       /* (the line was longer than 20 bytes) */
            if (again > x->capacity) {
                x->data = xrealloc(x->data, again);
                x->capacity = again;
            }
            continue;
        }
        char *line = (char *)x->data + x->length;
        size_t rest = offset;
        for (int d = 8; d >= 0; d -= 2) {
            size_t pair = rest % 100;
            rest /= 100;
            line[d] = pairs[2 * pair];
            line[d + 1] = pairs[2 * pair + 1];
        }
        memcpy(line + 10, " 00000 n \n", 10);
        x->length += 20;
    }
}

/* ---- the /ID ----
 * The /ID is an MD5 of MD5s (its definition is the core's, see the deviations). Its input is the file's small bytes up to the
 * cross-reference table, with the digest of each blob in its place (the table and the trailer follow from them). The input is cut
 * into leaves: the part before the first page in blocks of ID_BLOCK_BYTES; one leaf for each page, from "N 0 obj" of its content
 * stream to the end of its span (that is "N 0 obj", the digest of the content stream and the digest of the span, which is a blob);
 * and the part after the last page in blocks of ID_BLOCK_BYTES. The /ID is the MD5 of the MD5s of the leaves, in that order.
 * A warm build makes again only the leaves whose input changed: a page's leaf is kept in its cache entry with its span (made for the
 * same numbers, cobj among them, and the entry's own content stream), and the blocks of the two other parts are kept with the bytes
 * they were made from; a block is used again when its bytes are those of the last file's block at the same place, compared in
 * full. An edit costs the leaves it changes, the 16 bytes of each leaf hashed again at the top, and a comparison of the two parts'
 * bytes (no MD5). */
enum { ID_BLOCK_BYTES = 16384 };

typedef void (*IdFeed)(void *arg, const uint8_t *bytes, size_t length);

/* The /ID's input from mark a to mark b, piece by piece: the small bytes, each blob's digest in its place. */
static void id_range(const Pdf *w, IdMark a, IdMark b, IdFeed feed, void *arg) {
    size_t at = a.out;
    for (size_t i = a.ins; i < b.ins; ++i) {
        size_t to = w->ins[i].at;
        if (to > at) {
            feed(arg, w->out.data + at, to - at);
            at = to;
        }
        feed(arg, w->ins[i].digest, 16);
    }
    if (b.out > at) {
        feed(arg, w->out.data + at, b.out - at);
    }
}

/* The length of the /ID's input from mark a to mark b. */
static size_t id_range_length(IdMark a, IdMark b) {
    return (b.out - a.out) + 16 * (b.ins - a.ins);
}

static void id_md5_feed(void *arg, const uint8_t *bytes, size_t length) {
    tex_md5_update((TexMd5 *)arg, bytes, length);
}

/* A region being made again from its input, in place of the last file's (see "the /ID"). */
typedef struct {
    IdRegion *r;
    size_t old_length;              /* the last file's region */
    size_t old_blocks;
    size_t pos;                     /* bytes of the new region so far */
    size_t block_start;             /* where the open block begins */
    bool dirty;                     /* a byte of the open block differs from the last file's (or has none there) */
    size_t blocks;                  /* blocks closed */
    size_t hashed;                  /* bytes hashed */
    bool fault_idblock;             /* NUTEX_FAULT=idblock */
} IdRegionMake;

static void id_region_close_block(IdRegionMake *m) {
    IdRegion *r = m->r;
    size_t length = m->pos - m->block_start;
    if (length == 0) {
        return;
    }
    size_t j = m->blocks;
    bool old_same_length = false;
    if (j < m->old_blocks) {
        size_t old_start = j * ID_BLOCK_BYTES;
        size_t old_length = ID_BLOCK_BYTES;
        if (old_start + old_length > m->old_length) {
            old_length = m->old_length - old_start;
        }
        old_same_length = old_length == length;
    }
    bool reuse = old_same_length && !m->dirty;
    if (old_same_length && m->fault_idblock) {
        reuse = true;                       /* (fault: a block of the same length keeps its digest whatever its bytes) */
    }
    if (j >= r->digests_cap) {
        size_t cap = r->digests_cap;
        if (cap == 0) {
            cap = 16;
        }
        while (cap <= j) {
            cap = cap * 2;
        }
        r->digests = xrealloc(r->digests, cap * sizeof *r->digests);
        r->digests_cap = cap;
    }
    if (!reuse) {
        tex_md5(r->bytes + m->block_start, length, r->digests[j]);
        m->hashed += length;
    }
    m->blocks += 1;
    m->block_start = m->pos;
    m->dirty = false;
}

static void id_region_feed(void *arg, const uint8_t *bytes, size_t length) {
    IdRegionMake *m = arg;
    IdRegion *r = m->r;
    size_t done = 0;
    while (done < length) {
        size_t room = ID_BLOCK_BYTES - (m->pos - m->block_start);
        size_t take = length - done;
        if (take > room) {
            take = room;
        }
        if (m->pos + take > r->cap) {
            size_t cap = r->cap;
            if (cap == 0) {
                cap = ID_BLOCK_BYTES;
            }
            while (cap < m->pos + take) {
                cap = cap * 2;
            }
            r->bytes = xrealloc(r->bytes, cap);
            r->cap = cap;
        }
        if (!m->dirty) {
            /* (the old bytes at this place, if the last region reached it; the part of the block before it is equal already) */
            bool equal = m->pos + take <= m->old_length && memcmp(r->bytes + m->pos, bytes + done, take) == 0;
            if (!equal) {
                m->dirty = true;
            }
        }
        if (m->dirty) {
            memcpy(r->bytes + m->pos, bytes + done, take);
        }
        done += take;
        m->pos += take;
        if (m->pos - m->block_start == ID_BLOCK_BYTES) {
            id_region_close_block(m);
        }
    }
}

/* Makes region r again from the input between marks a and b; returns the bytes hashed. */
static size_t id_region_make(const Pdf *w, IdRegion *r, IdMark a, IdMark b, bool fault_idblock) {
    IdRegionMake m;
    memset(&m, 0, sizeof m);
    m.r = r;
    m.old_length = r->length;
    m.old_blocks = r->ndigests;
    m.fault_idblock = fault_idblock;
    id_range(w, a, b, id_region_feed, &m);
    id_region_close_block(&m);
    r->length = m.pos;
    r->ndigests = m.blocks;
    return m.hashed;
}

/* The leaf of the page whose input runs from mark a to mark b. */
static void id_page_leaf(const Pdf *w, IdMark a, IdMark b, uint8_t leaf[16]) {
    TexMd5 m;
    tex_md5_init(&m);
    id_range(w, a, b, id_md5_feed, &m);
    tex_md5_final(&m, leaf);
}

/* The /ID of the file assembled in w, whose input ends at mark end (before the cross-reference table). */
static void id_digest(struct PdfCache *c, const Pdf *w, IdMark end, PdfStats *st, uint8_t digest[16]) {
    bool fault_idblock = pdf_fault("idblock");
    IdMark start;
    start.out = 0;
    start.ins = 0;
    size_t hashed = 0;
    hashed += id_region_make(w, &c->id_head, start, w->head_end, fault_idblock);
    hashed += id_region_make(w, &c->id_tail, w->tail_start, end, fault_idblock);
    TexMd5 m;
    tex_md5_init(&m);
    if (c->id_head.ndigests > 0) {
        tex_md5_update(&m, (const uint8_t *)c->id_head.digests, 16 * c->id_head.ndigests);
    }
    if (w->nleaves > 0) {
        tex_md5_update(&m, (const uint8_t *)w->leaves, 16 * w->nleaves);
    }
    if (c->id_tail.ndigests > 0) {
        tex_md5_update(&m, (const uint8_t *)c->id_tail.digests, 16 * c->id_tail.ndigests);
    }
    tex_md5_final(&m, digest);
    st->id_bytes = c->id_head.length + w->id_page_bytes + c->id_tail.length;
    st->id_hashed = hashed + w->id_page_hashed;
}

/* A file of one page for a `nutex serve` client (pdf_view_*, roadmap 5.67): the page's index among the document's pages (its reserved
 * number is the document's). NULL for the document's own file. */
typedef struct {
    size_t page_index;
} AssembleView;

/* The next reference "N 0 R" in text[*at, length), its number in *num; *at moves past it. False when there is none. A number in a
 * string is taken as a reference too, which only adds an object to what a page needs. */
static bool next_text_reference(const uint8_t *text, size_t length, size_t *at, long *num) {
    while (*at < length) {
        size_t r = *at;
        *at += 1;
        if (text[r] != 'R') {
            continue;
        }
        if (r + 1 < length) {
            uint8_t after = text[r + 1];
            bool ends = after == ' ' || after == '\n' || after == '\r' || after == '\t' || after == '/' || after == '>' ||
                        after == ']' || after == '<' || after == '[' || after == '(' || after == ')';
            if (!ends) {
                continue;
            }
        }
        /* backwards: blanks, the generation 0, blanks, the number */
        size_t q = r;
        size_t blanks = 0;
        while (q > 0 && (text[q - 1] == ' ' || text[q - 1] == '\n' || text[q - 1] == '\r' || text[q - 1] == '\t')) {
            q -= 1;
            blanks += 1;
        }
        if (blanks == 0 || q == 0 || text[q - 1] != '0') {
            continue;
        }
        q -= 1;
        blanks = 0;
        while (q > 0 && (text[q - 1] == ' ' || text[q - 1] == '\n' || text[q - 1] == '\r' || text[q - 1] == '\t')) {
            q -= 1;
            blanks += 1;
        }
        if (blanks == 0) {
            continue;
        }
        size_t digits_end = q;
        while (q > 0 && text[q - 1] >= '0' && text[q - 1] <= '9') {
            q -= 1;
        }
        if (q == digits_end || digits_end - q > 9) {
            continue;
        }
        if (q > 0 && (text[q - 1] == '.' || text[q - 1] == '-' || text[q - 1] == '+')) {
            continue;
        }
        long value = 0;
        for (size_t k = q; k < digits_end; ++k) {
            value = value * 10 + (long)(text[k] - '0');
        }
        *num = value;
        return true;
    }
    return false;
}

/* What the item at `from` (a page, a form or an object) refers to that is not yet in `seen`: by its operations (\pdfrefobj,
 * \pdfrefxform, \pdfrefximage) and, in raw text, by number (a page's or a form's resources and attributes, an object's
 * dictionary and contents: pgf names its graphics states and patterns so). Each found is marked, appended to `found` and, unless
 * an image, pushed on `work` to be followed in turn. */
static void needs_of(const LastDefs *defs, PdfItem *from, bool *seen, size_t *found, size_t *nfound, size_t *work, size_t *nwork) {
    static const int kinds[3] = { PI_OBJ, PI_XFORM, PI_XIMAGE };
    if (from->kind == PI_PAGE || from->kind == PI_XFORM) {
        item_ref_ops(from);
        for (size_t q = 0; q < from->nref_ops; ++q) {
            const POp *op = PDF_OP(from, from->ref_ops[q]);
            int want = -1;
            if (op->kind == PO_REFOBJ) {
                want = PI_OBJ;
            } else if (op->kind == PO_REFXFORM) {
                want = PI_XFORM;
            } else if (op->kind == PO_REFXIMAGE) {
                want = PI_XIMAGE;
            }
            if (want < 0) {
                continue;
            }
            long i = last_def(defs, want, op->font);
            if (i < 0 || seen[i]) {
                continue;
            }
            seen[i] = true;
            found[*nfound] = (size_t)i;
            *nfound += 1;
            if (want != PI_XIMAGE) {
                work[*nwork] = (size_t)i;
                *nwork += 1;
            }
        }
    }
    if (from->kind == PI_XIMAGE) {
        return;
    }
    const uint32_t offs[2] = { from->attr_off, from->res_off };
    const uint32_t lens[2] = { from->attr_len, from->res_len };
    for (int t = 0; t < 2; ++t) {
        const uint8_t *text = from->text + offs[t];
        size_t at = 0;
        long num = 0;
        while (next_text_reference(text, lens[t], &at, &num)) {
            for (int k = 0; k < 3; ++k) {
                long i = last_def(defs, kinds[k], num);
                if (i < 0 || seen[i]) {
                    continue;
                }
                seen[i] = true;
                found[*nfound] = (size_t)i;
                *nfound += 1;
                if (kinds[k] != PI_XIMAGE) {
                    work[*nwork] = (size_t)i;
                    *nwork += 1;
                }
            }
        }
    }
}

/* What a page needs in a file of its own, followed from the page through forms and objects (needs_of): the positions among
 * `items` (count of them) of the last definitions found, in the order found, put in `found` (room for count); `seen` (count, all
 * false) marks them. Returns how many. The page file writes exactly these (pdf_assemble), and two pages that need equal items
 * in the same order look the same (view_page_make). */
/* The objects of the document's file (emit[i] for item i): those asked for at once and those that a page or a written form refers to
 * (the last definition of a number, found in `defs`). */
static void emit_written(const LastDefs *defs, const struct PdfState *p, bool *emit) {
    size_t *work = xmalloc((p->count + 1) * sizeof *work);         /* the written forms whose references are still to be followed */
    size_t nwork = 0;
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        bool object = it->kind == PI_OBJ || it->kind == PI_XFORM || it->kind == PI_XIMAGE;
        if (object && (it->flags & OBJF_IMMEDIATE)) {
            emit[i] = true;
            if (it->kind == PI_XFORM) {
                work[nwork] = i;
                nwork += 1;
            }
        }
    }
    for (size_t j = 0; j < p->count; ++j) {
        if (p->items[j]->kind != PI_PAGE) {
            continue;
        }
        emit_references(defs, p, j, emit, work, &nwork);
    }
    while (nwork > 0) {
        nwork -= 1;
        emit_references(defs, p, work[nwork], emit, work, &nwork);
    }
    free(work);
}

/* ---- the end of the job: pdfTeX's warnings about the font attributes, and its list of the font files it embeds ----
 * As pdfTeX writes the fonts at the end of the job ("Output fonts definition") it warns of fonts of one object with other attributes
 * than its owner's (font_attrs_resolve), then writes the bitmap fonts, newest first (it makes a font object at the head of its list),
 * naming each PK file " <path>" in the log, then the Type 1 programs in the order of their file names, then SlantFont and
 * ExtendFont (the tree of font descriptors), each "<path>", or "<<path>>" for a program embedded whole. A bitmap font that cannot be
 * had stops it where its turn comes (print_pages_written): the PK files of the fonts first used after it are named before the
 * error, and no Type 1 program. What is printed is a function of the items, the fonts' identity data and a few cells, put into the
 * report (pdf_end_report) that the replay of the final unit compares in full. */
enum { END_FONT_SUBSET = 0, END_FONT_WHOLE = 1, END_FONT_PK = 2 };

typedef struct {
    const char *name;               /* the file name of the map line */
    double slant, extend;
    const char *path;
    bool whole;
} EndType1;

static int end_type1_compare(const void *a, const void *b) {
    const EndType1 *x = a;
    const EndType1 *y = b;
    int c = strcmp(x->name, y->name);
    if (c != 0) {
        return c;
    }
    if (x->slant < y->slant) {
        return -1;
    }
    if (x->slant > y->slant) {
        return 1;
    }
    if (x->extend < y->extend) {
        return -1;
    }
    if (x->extend > y->extend) {
        return 1;
    }
    return 0;
}

static void end_put_u32(StrBuf *out, size_t n) {
    for (int byte = 0; byte < 4; ++byte) {
        strbuf_append(out, (uint8_t)((n >> (8 * byte)) & 0xff));
    }
}

static size_t end_get_u32(const uint8_t *data, size_t length, size_t *at) {
    if (*at + 4 > length) {
        return 0;
    }
    size_t n = 0;
    for (int byte = 0; byte < 4; ++byte) {
        n |= (size_t)data[*at + (size_t)byte] << (8 * byte);
    }
    *at += 4;
    return n;
}

static void end_put_entry(StrBuf *out, int kind, const char *path) {
    strbuf_append(out, (uint8_t)kind);
    size_t n = strlen(path);
    end_put_u32(out, n);
    strbuf_append_bytes(out, (const uint8_t *)path, n);
}

typedef struct {
    long owner;
    long other;
} EndConflict;

static int end_conflict_compare(const void *a, const void *b) {
    const EndConflict *x = a;
    const EndConflict *y = b;
    if (x->other < y->other) {
        return -1;
    }
    if (x->other > y->other) {
        return 1;
    }
    return 0;
}

/* The report: the named destinations missing (pdf_missing_dest_names), its length first in four bytes; the number of attribute
 * warnings and for each the owner and the other font (four bytes each); then each font file as a byte (END_FONT_*), the length of
 * its path in four bytes and the path. Cells are peeked: the whole report is compared. */
void pdf_end_report(TexState *s, StrBuf *out) {
    StrBuf dests = {0};
    pdf_missing_dest_names(s, &dests);
    end_put_u32(out, dests.length);
    strbuf_append_bytes(out, dests.data, dests.length);
    strbuf_free(&dests);
    struct PdfState *p = s->pdf;
    if (p == NULL || p->pages == 0 || cell_peek(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0) {
        end_put_u32(out, 0);
        return;
    }
    /* the fonts the file shows, numbered in order of first use as the writer numbers them */
    LastDefs defs;
    last_defs_build(&defs, p->items, p->count);
    bool *emit = xcalloc(p->count + 1, sizeof *emit);
    emit_written(&defs, p, emit);
    item_facts(s, p, emit);
    int *font_num = xcalloc(s->nfonts + 1, sizeof *font_num);
    long *font_order = xmalloc((s->nfonts + 1) * sizeof *font_order);
    int nfont = 0;
    for (size_t i = 0; i < p->count; ++i) {
        const PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE && !(it->kind == PI_XFORM && emit[i])) {
            continue;
        }
        for (size_t k = 0; k < it->nfonts; ++k) {
            if (font_num[it->fonts[k]] == 0) {
                nfont += 1;
                font_num[it->fonts[k]] = nfont;
                font_order[nfont - 1] = it->fonts[k];
            }
        }
    }
    /* (the programs that replace fonts of included figures are written with the others) */
    FigureFonts figs;
    figure_fonts_collect(s, p, emit, &figs);
    free(emit);
    last_defs_free(&defs);
    /* the warnings, in the order of the other font's number */
    FontAttrs attrs;
    font_attrs_collect(s, p, &attrs);
    EndConflict *conflicts = xmalloc((s->nfonts + 1) * sizeof *conflicts);
    size_t nconflicts = 0;
    long *found = xmalloc((s->nfonts + 1) * sizeof *found);
    for (int i = 0; i < nfont && attrs.any; ++i) {
        long font = font_order[i];
        bool pk = font_is_pk(s, font);
        bool first_of_name = true;
        for (int j = 0; j < i && !pk; ++j) {
            if (!font_is_pk(s, font_order[j]) && strcmp(font_of(s, font_order[j])->name, font_of(s, font)->name) == 0) {
                first_of_name = false;
            }
        }
        if (!first_of_name) {
            continue;
        }
        const uint8_t *text = NULL;
        size_t length = 0;
        size_t nfound = 0;
        font_attrs_resolve(s, &attrs, font, !pk, font_num, &text, &length, found, &nfound);
        for (size_t k = 0; k < nfound; ++k) {
            conflicts[nconflicts].owner = font;
            conflicts[nconflicts].other = found[k];
            nconflicts += 1;
        }
    }
    free(found);
    font_attrs_free(&attrs);
    qsort(conflicts, nconflicts, sizeof *conflicts, end_conflict_compare);
    end_put_u32(out, nconflicts);
    for (size_t k = 0; k < nconflicts; ++k) {
        end_put_u32(out, (size_t)conflicts[k].owner);
        end_put_u32(out, (size_t)conflicts[k].other);
    }
    free(conflicts);
    /* the bitmap fonts, newest first, down to the one that cannot be had */
    long bad = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_BADFONT)) - 1;
    long next = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_PDF_USED_TOP));
    size_t steps = 0;
    while (next != 0) {
        long font = next - 1;
        if (font < 0 || (size_t)font >= s->nfonts || steps > s->nfonts) {
            tex_fatal(s, "This can't happen (font chain)");
        }
        steps += 1;
        next = (long)cell_peek(s, FONTEXP_CELL(font, FX_PDF_USED)) - 1;
        if (font == bad) {
            break;
        }
        if (font_num[font] == 0) {
            continue;                       /* (a form that is not written) */
        }
        long dpi = (long)cell_peek(s, FONTEXP_CELL(font, FX_PDF_PK));
        if (dpi == 0) {
            continue;
        }
        const char *name = font_of(s, font)->name;
        const char *path = pk_table_path(p->pk_table, name, dpi);
        if (path == NULL) {
            /* (a loaded session: the process has not looked for the file yet) */
            pdf_font_pk(s, font, dpi, NULL, NULL);
            path = pk_table_path(p->pk_table, name, dpi);
        }
        if (path == NULL) {
            tex_fatal(s, "This can't happen (the PK file of %s at %ld is gone)", name, dpi);
        }
        end_put_entry(out, END_FONT_PK, path);
    }
    /* the Type 1 programs */
    if (bad < 0) {
        EndType1 *programs = xmalloc(((size_t)nfont + figs.count + 1) * sizeof *programs);
        size_t nprograms = 0;
        for (size_t i = 0; i < (size_t)nfont + figs.count; ++i) {
            const PdfFont *pf = NULL;
            if (i < (size_t)nfont) {
                long font = font_order[i];
                if (font_is_pk(s, font)) {
                    continue;
                }
                pf = font_lookup(s, font_of(s, font)->name);
            } else {
                size_t index = figs.fonts[i - (size_t)nfont].pf_index;
                if (index == SIZE_MAX) {
                    continue;
                }
                pf = &p->fonts[index];
            }
            if (!pf->ok || pf->pfb_path == NULL) {
                continue;
            }
            EndType1 entry;
            entry.name = pf->pfb_name;
            entry.slant = pf->slant;
            entry.extend = pf->extend;
            entry.path = pf->pfb_path;
            entry.whole = pf->full;
            bool seen = false;
            for (size_t k = 0; k < nprograms; ++k) {
                if (end_type1_compare(&programs[k], &entry) == 0) {
                    seen = true;
                }
            }
            if (!seen) {
                programs[nprograms] = entry;
                nprograms += 1;
            }
        }
        qsort(programs, nprograms, sizeof *programs, end_type1_compare);
        for (size_t k = 0; k < nprograms; ++k) {
            int kind = END_FONT_SUBSET;
            if (programs[k].whole) {
                kind = END_FONT_WHOLE;
            }
            end_put_entry(out, kind, programs[k].path);
        }
        free(programs);
    }
    figure_fonts_free(&figs);
    free(font_num);
    free(font_order);
}

/* At the end of the job pdfTeX says which named destinations were referred to and never made (the writer then makes a fixed one),
 * then, as it writes the fonts, which fonts have conflicting attributes and which font files it embeds (pdf_end_report). */
void pdf_report_end_of_job(TexState *s) {
    if (!s->pdf) {
        return;
    }
    StrBuf report = {0};
    pdf_end_report(s, &report);
    rec_note_dest_report(s, report.data, report.length);
    const uint8_t *data = report.data;
    size_t length = report.length;
    size_t at = 0;
    size_t dests_end = end_get_u32(data, length, &at);
    dests_end += at;
    while (at < dests_end) {
        size_t n = end_get_u32(data, length, &at);
        print_end_statistics_line(s);
        print_ln(s);
        print_str(s, "pdfTeX warning (dest): name{");
        for (size_t k = 0; k < n; ++k) {
            print_code(s, data[at + k]);
        }
        at += n;
        print_str(s, "} has been referenced but does not exist, replaced by a fixed one");
        print_ln(s);
        print_ln(s);
        history_at_least(s, HISTORY_WARNING);
    }
    size_t nconflicts = end_get_u32(data, length, &at);
    for (size_t k = 0; k < nconflicts; ++k) {
        long owner = (long)end_get_u32(data, length, &at);
        long other = (long)end_get_u32(data, length, &at);
        print_end_statistics_line(s);
        print_ln(s);
        print_str(s, "pdfTeX warning (\\pdffontattr): fonts ");
        print_font_id(s, owner);
        print_str(s, " and ");
        print_font_id(s, other);
        print_str(s, " have conflicting attributes; I will ignore the attributes assigned to ");
        print_font_id(s, owner);
        print_ln(s);
        print_ln(s);
        history_at_least(s, HISTORY_WARNING);
    }
    if (at < length) {
        print_end_statistics_line(s);
    }
    while (at < length) {
        int kind = data[at];
        at += 1;
        size_t n = end_get_u32(data, length, &at);
        if (kind == END_FONT_PK) {
            print_str(s, " <");
        } else if (kind == END_FONT_WHOLE) {
            print_str(s, "<<");
        } else {
            print_str(s, "<");
        }
        for (size_t k = 0; k < n && at + k < length; ++k) {
            print_code(s, data[at + k]);
        }
        at += n;
        if (kind == END_FONT_WHOLE) {
            print_str(s, ">>");
        } else {
            print_str(s, ">");
        }
    }
    strbuf_free(&report);
}

static size_t page_needs(const LastDefs *defs, PdfItem *const *items, size_t count, PdfItem *page, bool *seen, size_t *found) {
    size_t *work = xmalloc((count + 1) * sizeof *work);
    size_t nwork = 0;
    size_t nfound = 0;
    needs_of(defs, page, seen, found, &nfound, work, &nwork);
    while (nwork > 0) {
        nwork -= 1;
        needs_of(defs, items[work[nwork]], seen, found, &nfound, work, &nwork);
    }
    free(work);
    return nfound;
}

/* The file is assembled in the buffers the cache kept from the last one (emptied; entries of the table not written are free, zero). */
static void asm_take_buffers(Pdf *w, struct PdfCache *c) {
    w->out = c->spare_out;
    w->out.length = 0;
    memset(&c->spare_out, 0, sizeof c->spare_out);
    w->x = c->spare_x;
    w->xcap = c->spare_xcap;
    if (w->xcap > 0) {
        memset(w->x, 0, w->xcap * sizeof *w->x);
    }
    c->spare_x = NULL;
    c->spare_xcap = 0;
    w->ins = c->spare_ins;
    w->icap = c->spare_icap;
    c->spare_ins = NULL;
    c->spare_icap = 0;
}

/* Once the file has been written its buffers go back to the cache (it holds one set: those of the largest file go). */
static void asm_give_buffers(Pdf *w, struct PdfCache *c) {
    if (c == NULL) {
        return;
    }
    if (w->out.capacity > c->spare_out.capacity) {
        strbuf_free(&c->spare_out);
        c->spare_out = w->out;
        memset(&w->out, 0, sizeof w->out);
    }
    if (w->xcap > c->spare_xcap) {
        free(c->spare_x);
        c->spare_x = w->x;
        c->spare_xcap = w->xcap;
        w->x = NULL;
        w->xcap = 0;
    }
    if (w->icap > c->spare_icap) {
        free(c->spare_ins);
        c->spare_ins = w->ins;
        c->spare_icap = w->icap;
        w->ins = NULL;
        w->icap = 0;
    }
}

static bool pdf_assemble(TexState *s, Pdf *wp, PdfStats *st, const AssembleView *view) {
    struct PdfState *p = s->pdf;
    memset(st, 0, sizeof *st);
    if (!p || !p->pages) return false;
    double t0 = now_ms();
    if (!p->cache) p->cache = xcalloc(1, sizeof *p->cache);
    struct PdfCache *cache = p->cache;
    cache->memo_clock += 1;
    cache->memo_evicted = 0;
    cache->memo_refused = 0;
    Pdf w = {0};
    w.st = st;
    asm_take_buffers(&w, cache);
    bool far_failed = false;                /* a far page's operations could not be read back (5.87) */
    /* the object numbers pdfTeX would have handed out (pdfext.c, "object numbers") come first: those TeX saw (\\pdfobj, forms,
     * images, annotations, links, pages referred to) are the objects' numbers here too. The file's own objects follow: catalog, page
     * tree, information dictionary, fonts, pages, then what the extensions need. The first of them is rounded up to a multiple of 256,
     * so that a page that takes a few more numbers of pdfTeX's does not move the numbers of the fonts and pages, which the pages kept
     * from the build before (page_span) and the font blocks are keyed by. A number that nothing was written for stays a free entry of
     * the cross-reference table. */
    size_t R = (size_t)pdf_objects_peek(s);
    R = (R + 255) / 256 * 256;
    pdf_xgrow(&w, R + 3);
    w.nx = R;
    w.nmax = R;
    const size_t catalog_num = R + 1, pages_num = R + 2, info_num = R + 3;
    /* the objects that are written: those asked for at once and those that a page or a written form refers to (the last definition
     * of a number, found in the index) */
    LastDefs defs;
    last_defs_build(&defs, p->items, p->count);
    bool *emit = xcalloc(p->count + 1, sizeof *emit);
    if (view == NULL) {
        emit_written(&defs, p, emit);
    } else {
        /* a file of one page writes what the page needs and nothing else, not even what was written at once */
        size_t *found = xmalloc((p->count + 1) * sizeof *found);
        for (size_t j = 0; j < p->count; ++j) {
            if (p->items[j]->kind == PI_PAGE) {
                page_needs(&defs, p->items, p->count, p->items[j], emit, found);
            }
        }
        free(found);
    }
    item_facts(s, p, emit);
    /* fonts used, numbered in order of first use */
    int *font_num = xcalloc(s->nfonts + 1, sizeof *font_num);
    int nfont = 0;
    long *font_order = xmalloc((s->nfonts + 1) * sizeof *font_order);
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE && !(it->kind == PI_XFORM && emit[i])) continue;
        for (size_t k = 0; k < it->nfonts; ++k)
            if (!font_num[it->fonts[k]]) { font_num[it->fonts[k]] = ++nfont; font_order[nfont - 1] = it->fonts[k]; }
    }
    const PdfItem *first = NULL;
    for (size_t i = 0; i < p->count; ++i) if (p->items[i]->kind == PI_PAGE) { first = p->items[i]; break; }
    int level = first->compress;
    strbuf_printf(&w.out, "%%PDF-1.%d\n", first->minor < 0 ? 0 : first->minor > 9 ? 9 : first->minor);
    put(&w.out, "%\xd0\xd4\xc5\xd8\n");
    /* fonts with the same TFM name share their dictionary; Tf carries the size */
    int *font_share = xcalloc((size_t)nfont + 1, sizeof *font_share);
    for (int i = 0; i < nfont; ++i) {
        font_share[i] = -1;
        if (font_is_pk(s, font_order[i])) {
            continue;                               /* (a bitmap font is not scalable: an object of its own) */
        }
        for (int j = 0; j < i; ++j) {
            if (font_is_pk(s, font_order[j])) {
                continue;
            }
            if (font_is_native_pdf(s, font_order[i]) != font_is_native_pdf(s, font_order[j])) {
                continue;
            }
            if (!strcmp(font_of(s, font_order[i])->name, font_of(s, font_order[j])->name)) {
                if (font_share[j] >= 0) {
                    font_share[i] = font_share[j];
                } else {
                    font_share[i] = j;
                }
                break;
            }
        }
    }
    /* object numbers: 1 catalog, 2 pages, 3 info, then the font blocks (fonts_plan), then the pages. A font program that cannot be
     * read is an error here, before anything of the file has been made. */
    FontsPlan fp;
    memset(&fp, 0, sizeof fp);
    char font_error[T1_ERROR_MAX];
    size_t next = R + 4;
    bool tounicode = cell_peek(s, CELL(REGION_INT, INT_PDFGENTOUNICODE)) > 0;
    FontAttrs attrs;
    font_attrs_collect(s, p, &attrs);
    FigureFonts figs;
    figure_fonts_collect(s, p, emit, &figs);
    if (!fonts_plan(s, p, cache, level, tounicode, emit, font_num, nfont, font_order, font_share, &attrs, &figs, &next, &fp, font_error,
                    sizeof font_error)) {
        font_attrs_free(&attrs);
        figure_fonts_free(&figs);
        fonts_plan_free(&fp);
        free(emit);
        last_defs_free(&defs);
        free(font_num);
        free(font_order);
        free(font_share);
        asm_free(&w);
        if (view != NULL) {
            /* a file of one page is not the document's: its failure is said and the build goes on (the document's file meets the
             * same font and stops the build there, as pdfTeX does) */
            fprintf(stderr, "NuTeX: the page file cannot be written: %s\n", font_error);
            return false;
        }
        tex_fatal(s, "pdfTeX error: %s", font_error);
    }
    /* what the fonts of included figures that are replaced refer to: the descriptor and the name of their program */
    for (size_t f = 0; f < figs.count; ++f) {
        FigureFont *font = &figs.fonts[f];
        if (font->pf_index == SIZE_MAX) {
            continue;
        }
        const FontGroup *group = &fp.groups[font->group];
        const FontPlan *owner = &fp.plans[group->owner];
        const char *psname = p->fonts[owner->pf_index].psname;
        font->desc_obj = owner->desc_obj;
        font->new_base_font = xmalloc(strlen(psname) + T1_TAG_LENGTH + 2);
        if (group->subset) {
            sprintf(font->new_base_font, "%s+%s", group->tag, psname);
        } else {
            sprintf(font->new_base_font, "%s", psname);
        }
    }
    /* the bitmap fonts follow the ToUnicode CMaps */
    PkPlan *pk_plans = xcalloc((size_t)nfont + 1, sizeof *pk_plans);
    if (!pk_plans_make(s, p, level, page_digits(first->digits), emit, font_num, nfont, font_order, font_share, &attrs, &next,
                       pk_plans, font_error, sizeof font_error)) {
        font_attrs_free(&attrs);
        figure_fonts_free(&figs);
        pk_plans_free(pk_plans, nfont);
        fonts_plan_free(&fp);
        free(emit);
        last_defs_free(&defs);
        free(font_num);
        free(font_order);
        free(font_share);
        asm_free(&w);
        if (view != NULL) {
            fprintf(stderr, "NuTeX: the page file cannot be written: %s\n", font_error);
            return false;
        }
        tex_fatal(s, "pdfTeX error: %s", font_error);
    }
    font_attrs_free(&attrs);
    size_t npages = p->pages;
    size_t *font_obj = xcalloc((size_t)nfont + 1, sizeof *font_obj);
    for (int i = 0; i < nfont; ++i) {
        if (fp.plan_of[i] == SIZE_MAX && font_share[i] >= 0) {
            font_obj[i] = pk_plans[font_share[i]].first_object;     /* (a native font of the same name at another size) */
        } else if (fp.plan_of[i] == SIZE_MAX) {
            font_obj[i] = pk_plans[i].first_object;
        } else {
            font_obj[i] = fp.plans[fp.plan_of[i]].obj;
        }
    }
    /* the pages: a content stream and a page dictionary each, the dictionary under the number reserved for it if there is one */
    size_t *cnum = xmalloc((npages + 1) * sizeof *cnum), *dnum = xmalloc((npages + 1) * sizeof *dnum);
    size_t *annot_cont = xmalloc((npages + 1) * sizeof *annot_cont);        /* per page: the number before its first continuation piece */
    size_t page_index = 0;
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE) {
            continue;
        }
        if (page_index >= npages) {
            tex_fatal(s, "This can't happen (page count)");
        }
        cnum[page_index] = next++;
        size_t reserved = 0;
        size_t document_index = page_index;
        if (view != NULL) {
            document_index = view->page_index;
        }
        if (document_index < 65535) {
            reserved = (size_t)cell_peek(s, CELL(REGION_PSEUDO, PS_PAGEOBJ_BASE + (uint32_t)document_index + 1));
        }
        if (reserved) {
            dnum[page_index] = reserved;
        } else {
            dnum[page_index] = next++;
        }
        /* The pieces of a link that continues it (op->font 0) are numbered here, in file order right after the page's dictionary:
         * their numbers are the writer's and no \pdflast... can show them (roadmap 5.36). */
        annot_cont[page_index] = next - 1;
        item_ref_ops(it);
        for (size_t q = 0; q < it->nref_ops; ++q) {
            const POp *op = PDF_OP(it, it->ref_ops[q]);
            if (op->kind == PO_ANNOT && op->font == 0) {
                ++next;
            }
        }
        ++page_index;
    }
    if (page_index != npages) {
        tex_fatal(s, "This can't happen (page count)");
    }
    /* 2: pages */
    pdf_begin_obj_num(&w, pages_num);
    put(&w.out, "<<\n/Type /Pages\n/Kids [");
    for (size_t i = 0; i < npages; ++i) {
        put_ref(&w.out, dnum[i]);
        put(&w.out, " ");
    }
    strbuf_printf(&w.out, "]\n/Count %zu\n", npages);
    if (view == NULL) {
        /* (\\pdfpagesattr is shown as tokens, which reads the cells of the escape character and the meanings: a file of one page,
         * made inside a unit, leaves it out so as not to add reads to the unit) */
        uint32_t index = (uint32_t)cell_peek(s, CELL(REGION_TOKS, TOKS_PDFPAGESATTR));
        if (index) {
            StrBuf *text = sb_new(s);
            StrBuf *saved = s->capture;
            s->capture = text;
            token_show(s, toktab_get(s, index));
            s->capture = saved;
            strbuf_append_bytes(&w.out, text->data, text->length);
            put(&w.out, "\n");
            sb_free(s, text);
        }
    }
    put(&w.out, ">>\nendobj\n");
    /* 3: info */
    if (cell_peek(s, CELL(REGION_INT, INT_PDFOMITINFODICT)) != 0) {
        tex_unsupported(s, "\\pdfomitinfodict (a PDF file without an /Info dictionary)");
    }
    pdf_begin_obj_num(&w, info_num);
    w.nx = R + 3;
    put(&w.out, "<<\n/Producer (NuTeX)\n/Creator (TeX)\n");
    if (cell_peek(s, CELL(REGION_INT, INT_PDFINFOOMITDATE)) == 0) {
        long year = (long)cell_peek(s, CELL(REGION_INT, INT_YEAR)), mon = (long)cell_peek(s, CELL(REGION_INT, INT_MONTH)),
             day = (long)cell_peek(s, CELL(REGION_INT, INT_DAY)), tm = (long)cell_peek(s, CELL(REGION_INT, INT_TIME));
        strbuf_printf(&w.out, "/CreationDate (D:%04ld%02ld%02ld%02ld%02ld00Z)\n/ModDate (D:%04ld%02ld%02ld%02ld%02ld00Z)\n", year, mon, day, tm / 60, tm % 60,
             year, mon, day, tm / 60, tm % 60);
    }
    for (size_t i = 0; i < p->count; ++i)
        if (p->items[i]->kind == PI_INFO) { strbuf_append_bytes(&w.out, p->items[i]->text, p->items[i]->ntext); put(&w.out, "\n"); }
    put(&w.out, ">>\nendobj\n");
    /* fonts and pages not in the cache are serialised first, their streams deflated by run_stream_jobs; then the objects are
     * placed in file order. A job's index is that of its cache entry. */
    StreamJob *jobs = xcalloc(2 * fp.plan_count + npages + 1, sizeof *jobs);
    size_t *job_font_entry = xcalloc(fp.plan_count + 1, sizeof *job_font_entry);
    size_t *job_page_entry = xcalloc(npages + 1, sizeof *job_page_entry);
    size_t njobs = 0;
    size_t nfont_jobs = 0;
    size_t *font_entry = xcalloc(fp.plan_count + 1, sizeof *font_entry);       /* index of each font block's cache entry */
    for (size_t i = 0; i < fp.plan_count; ++i) {
        FontPlan *plan = &fp.plans[i];
        const FontGroup *group = &fp.groups[plan->group];
        if (plan->hit >= 0) {
            font_entry[i] = (size_t)plan->hit;
            ++st->fonts_reused;
            continue;
        }
        long tfont = -1;
        if (!plan->figure) {
            tfont = font_order[plan->first];
        }
        StrBuf b = {0};
        size_t offs[3];
        font_block_serialise(s, p, &fp, i, tfont, &b, offs);
        cache->fonts = xgrow(cache->fonts, &cache->fcap, cache->nfonts + 1, sizeof *cache->fonts, 8);
        FontEnt *entry = &cache->fonts[cache->nfonts];
        memset(entry, 0, sizeof *entry);
        entry->tfm = xstrdup(p->fonts[plan->pf_index].tfm);
        entry->level = level;
        entry->tfont = tfont;
        entry->obj = plan->obj;
        entry->desc_obj = plan->desc_obj;
        entry->tu_obj = plan->tu_obj;
        entry->owner = plan->owner;
        entry->subset = group->subset;
        entry->all_glyphs = group->all_glyphs;
        memcpy(entry->tag, group->tag, sizeof entry->tag);
        memcpy(entry->chars, plan->chars, sizeof entry->chars);
        memcpy(entry->enc_chars, plan->enc_chars, sizeof entry->enc_chars);
        if (plan->owner) {
            entry->names = xmalloc(group->names_length + 1);
            memcpy(entry->names, group->names, group->names_length);
            entry->names_length = group->names_length;
        }
        if (plan->attr_length > 0) {
            entry->attr = bytes_copy(plan->attr, plan->attr_length);
            entry->attr_length = plan->attr_length;
        }
        entry->offs[0] = offs[0];
        entry->offs[1] = offs[1];
        entry->offs[2] = offs[2];
        font_entry[i] = cache->nfonts;
        if (plan->owner) {
            /* the program is deflated by a job; the entry's body is filled in when the jobs are done */
            StreamJob *job = &jobs[njobs];
            snprintf(job->extra, sizeof job->extra, "/Length1 %zu\n/Length2 %zu\n/Length3 %zu\n", plan->program.length1, plan->program.length2, plan->program.length3);
            job->data = plan->program.data;
            job->data_owned = plan->program.data;       /* (the job frees it) */
            job->length = plan->program.length;
            plan->program.data = NULL;
            job->kind = PDF_STREAM_FONT;
            job->level = level;
            job->out = b;
            job_font_entry[nfont_jobs] = cache->nfonts;
            nfont_jobs += 1;
            njobs += 1;
        } else {
            entry->body = b.data;
            entry->len = b.length;
            tex_md5(b.data, b.length, entry->digest);
        }
        cache->nfonts += 1;
        ++st->fonts_serialised;
    }
    /* the content streams of the pages not in the cache (a page equal to an earlier one of this file finds that one's entry) */
    size_t *page_entry = xcalloc(npages + 1, sizeof *page_entry);       /* index of each page's cache entry */
    ContentContext content_context;
    content_context.s = s;
    content_context.font_num = font_num;
    {
        size_t page_at = 0;
        for (size_t i = 0; i < p->count; ++i) {
            PdfItem *it = p->items[i];
            if (it->kind != PI_PAGE) {
                continue;
            }
            PageEnt *found = cache_page(cache, it, font_num);
            if (found != NULL) {
                page_entry[page_at] = (size_t)(found - cache->pages);
                page_at += 1;
                ++st->pages_reused;
                continue;
            }
            page_entry[page_at] = cache->npages;
            page_at += 1;
            StreamJob *job = &jobs[njobs];
            if (!pdf_item_need(it)) {
                far_failed = true;                      /* (said; no file is written, and the session is dropped: 5.87) */
                job->content_item = NULL;
            } else {
                job->content_item = it;                 /* (its content stream is made by the job) */
            }
            job->content = &content_context;
            job->kind = PDF_STREAM_PAGE;
            job->level = it->compress;
            cache->pages = xgrow(cache->pages, &cache->pcap, cache->npages + 1, sizeof *cache->pages, 16);
            job_page_entry[njobs - nfont_jobs] = cache->npages;
            PageEnt *e = &cache->pages[cache->npages++];
            memset(e, 0, sizeof *e);
            e->item = pdf_item_retain(it);
            e->fid = xmalloc((it->nfonts + 1) * sizeof *e->fid);
            e->fnum = xmalloc((it->nfonts + 1) * sizeof *e->fnum);
            e->nf = it->nfonts;
            for (size_t k = 0; k < it->nfonts; ++k) { e->fid[k] = it->fonts[k]; e->fnum[k] = font_num[it->fonts[k]]; }
            ++st->pages_serialised;
            /* a new entry is chained into its bucket (growing the table first when it is too full) */
            if (cache->npages * 2 > cache->nb) cache_rehash(cache);
            else { size_t b = item_hash(it) & (cache->nb - 1); e->next = cache->buckets[b]; cache->buckets[b] = cache->npages; }
            njobs += 1;
        }
    }
    size_t npage_jobs = njobs - nfont_jobs;
    /* the ToUnicode CMaps: made from the glyph names of each font dictionary and the glyph table as it is now */
    size_t *tu_entry = xcalloc(fp.plan_count + 1, sizeof *tu_entry);
    size_t *job_tu_entry = xcalloc(fp.plan_count + 1, sizeof *job_tu_entry);
    size_t ntu_jobs = 0;
    GlyphEntry *overlay_entries = NULL;
    if (tounicode) {
        glyph_format_build(s, p);
        GlyphTable format_table = { p->glyph_format, p->glyph_format_count, NULL };
        size_t overlay_count = 0;
        for (size_t i = 0; i < p->count; ++i) {
            if (p->items[i]->kind == PI_GLYPHUNI) {
                overlay_count += 1;
            }
        }
        overlay_entries = xmalloc((overlay_count + 1) * sizeof *overlay_entries);
        /* the table's bytes: the format's entries, a separator, then the document's entries in order (the sorted table is made from
         * them alone); a table unlike the last build's starts a new generation, under which no cached inputs are found */
        StrBuf table_bytes = {0};
        strbuf_append_bytes(&table_bytes, s->glyph_map.data, s->glyph_map.length);
        strbuf_append(&table_bytes, 1);
        size_t filled = 0;
        for (size_t i = 0; i < p->count; ++i) {
            const PdfItem *item = p->items[i];
            if (item->kind != PI_GLYPHUNI) {
                continue;
            }
            const char *name = (const char *)item->text;
            const char *value = name + strlen(name) + 1;
            overlay_entries[filled].name = name;
            overlay_entries[filled].value = value;
            filled += 1;
            strbuf_append_bytes(&table_bytes, (const uint8_t *)name, strlen(name) + 1);
            strbuf_append_bytes(&table_bytes, (const uint8_t *)value, strlen(value) + 1);
        }
        bool same_table = cache->tu_generation > 0 && cache->tu_table_length == table_bytes.length &&
                          memcmp(cache->tu_table, table_bytes.data, table_bytes.length) == 0;
        if (cache->tu_generation > 0 && pdf_fault("tutable")) {
            same_table = true;          /* (fault: a changed glyph table keeps the CMaps found by their inputs) */
        }
        if (same_table) {
            strbuf_free(&table_bytes);
        } else {
            free(cache->tu_table);
            cache->tu_table = table_bytes.data;         /* (the cache keeps the buffer) */
            cache->tu_table_length = table_bytes.length;
            cache->tu_generation += 1;
        }
        GlyphTable table = { overlay_entries, 0, &format_table };
        bool table_sorted = false;
        for (size_t i = 0; i < fp.plan_count; ++i) {
            const FontPlan *plan = &fp.plans[i];
            if (plan->tu_obj == 0) {
                continue;
            }
            const PdfFont *pf = &p->fonts[plan->pf_index];
            const char *names[256];
            for (int c = 0; c < 256; ++c) {
                names[c] = char_glyph_name(pf, c);
            }
            char ordering[512];
            tounicode_ordering(pf, ordering, sizeof ordering);
            /* the inputs of the CMap: TFM name, ordering, then each glyph name (a code without one: a lone 0x01) */
            StrBuf inputs = {0};
            strbuf_append_bytes(&inputs, (const uint8_t *)pf->tfm, strlen(pf->tfm) + 1);
            strbuf_append_bytes(&inputs, (const uint8_t *)ordering, strlen(ordering) + 1);
            for (int c = 0; c < 256; ++c) {
                if (names[c] == NULL) {
                    strbuf_append(&inputs, 1);
                } else {
                    strbuf_append(&inputs, 2);
                    strbuf_append_bytes(&inputs, (const uint8_t *)names[c], strlen(names[c]));
                }
                strbuf_append(&inputs, 0);
            }
            long hit = -1;
            for (size_t k = 0; k < cache->ntus; ++k) {
                const TuEnt *e = &cache->tus[k];
                if (e->level == level && e->obj == plan->tu_obj && e->generation == cache->tu_generation &&
                    e->inputs_length == inputs.length && memcmp(e->inputs, inputs.data, inputs.length) == 0) {
                    hit = (long)k;
                    break;
                }
            }
            if (hit >= 0) {
                tu_entry[i] = (size_t)hit;
                strbuf_free(&inputs);
                continue;
            }
            if (!table_sorted) {
                table.count = glyph_entries_sort_unique(overlay_entries, filled);
                table_sorted = true;
            }
            StrBuf text = {0};
            tounicode_cmap(&text, pf->tfm, ordering, names, &table);
            for (size_t k = 0; k < cache->ntus; ++k) {
                const TuEnt *e = &cache->tus[k];
                if (e->level == level && e->obj == plan->tu_obj && e->text_length == text.length && memcmp(e->text, text.data, text.length) == 0) {
                    hit = (long)k;
                    break;
                }
            }
            if (hit >= 0) {
                /* the same CMap from other inputs or under another table: its bytes stay; it is found by these inputs from now on */
                TuEnt *e = &cache->tus[hit];
                free(e->inputs);
                e->inputs = inputs.data;
                e->inputs_length = inputs.length;
                e->generation = cache->tu_generation;
                tu_entry[i] = (size_t)hit;
                strbuf_free(&text);
                continue;
            }
            cache->tus = xgrow(cache->tus, &cache->tucap, cache->ntus + 1, sizeof *cache->tus, 8);
            TuEnt *entry = &cache->tus[cache->ntus];
            memset(entry, 0, sizeof *entry);
            entry->level = level;
            entry->obj = plan->tu_obj;
            entry->text_length = text.length;
            entry->text = xmalloc(text.length + 1);
            memcpy(entry->text, text.data, text.length);
            entry->inputs = inputs.data;                /* (the entry keeps the buffer) */
            entry->inputs_length = inputs.length;
            entry->generation = cache->tu_generation;
            StreamJob *job = &jobs[njobs];
            job->data = text.data;
            job->data_owned = text.data;                /* (the job frees it) */
            job->length = text.length;
            job->kind = PDF_STREAM_CMAP;
            job->level = level;
            strbuf_printf(&job->out, "%zu 0 obj\n", plan->tu_obj);
            job_tu_entry[ntu_jobs] = cache->ntus;
            tu_entry[i] = cache->ntus;
            ntu_jobs += 1;
            njobs += 1;
            cache->ntus += 1;
        }
    }
    run_stream_jobs(jobs, njobs, st);
    for (size_t j = 0; j < njobs; ++j) {
        uint8_t **body = NULL;
        size_t *len = NULL;
        uint8_t *digest = NULL;
        if (j < nfont_jobs) {
            FontEnt *fe = &cache->fonts[job_font_entry[j]];
            body = &fe->body;
            len = &fe->len;
            digest = fe->digest;
        } else if (j >= nfont_jobs + npage_jobs) {
            TuEnt *te = &cache->tus[job_tu_entry[j - nfont_jobs - npage_jobs]];
            body = &te->body;
            len = &te->len;
            digest = te->digest;
        } else {
            PageEnt *e = &cache->pages[job_page_entry[j - nfont_jobs]];
            body = &e->body;
            len = &e->len;
            digest = e->digest;
        }
        *body = jobs[j].out.data;
        *len = jobs[j].out.length;
        memcpy(digest, jobs[j].digest, 16);
    }
    free(jobs);
    free(job_font_entry);
    free(job_page_entry);
    for (size_t i = 0; i < fp.plan_count; ++i) {
        const FontPlan *plan = &fp.plans[i];
        size_t o = w.nx + 1;
        if (o != plan->obj) {
            tex_fatal(s, "This can't happen (font object number)");
        }
        FontEnt *fe = &cache->fonts[font_entry[i]];
        fe->used = true;
        for (size_t k = 0; k < plan->objects; ++k) {          /* the objects of the block, at their offsets within it */
            pdf_xgrow(&w, w.nx + 1);
            w.x[w.nx++].offset = pdf_pos(&w) + fe->offs[k];
        }
        if (w.nx > w.nmax) {
            w.nmax = w.nx;
        }
        pdf_blob(&w, fe->body, fe->len, fe->digest);
    }
    /* the ToUnicode CMaps follow the font blocks */
    for (size_t i = 0; i < fp.plan_count; ++i) {
        const FontPlan *plan = &fp.plans[i];
        if (plan->tu_obj == 0) {
            continue;
        }
        if (w.nx + 1 != plan->tu_obj) {
            tex_fatal(s, "This can't happen (ToUnicode object number)");
        }
        TuEnt *te = &cache->tus[tu_entry[i]];
        te->used = true;
        pdf_xgrow(&w, w.nx + 1);
        w.x[w.nx].offset = pdf_pos(&w);
        w.nx += 1;
        if (w.nx > w.nmax) {
            w.nmax = w.nx;
        }
        pdf_blob(&w, te->body, te->len, te->digest);
    }
    free(tu_entry);
    free(job_tu_entry);
    free(overlay_entries);
    for (int i = 0; i < nfont; ++i) {
        const PkPlan *plan = &pk_plans[i];
        if (plan->objects == 0) {
            continue;
        }
        if (w.nx + 1 != plan->first_object) {
            tex_fatal(s, "This can't happen (bitmap font object number)");
        }
        for (size_t k = 0; k < plan->objects; ++k) {
            pdf_xgrow(&w, w.nx + 1);
            w.x[w.nx++].offset = pdf_pos(&w) + plan->offsets[k];
        }
        if (w.nx > w.nmax) {
            w.nmax = w.nx;
        }
        strbuf_append_bytes(&w.out, plan->body.data, plan->body.length);
    }
    pk_plans_free(pk_plans, nfont);
    /* pages: the content stream (a blob of the cache), then the dictionary and the annotation objects, which are the page's span
     * (page_span_write; copied from the cache entry when it was written for the same numbers) */
    int *mark = xcalloc((size_t)s->nfonts + 1, sizeof *mark);
    size_t pageno = 0;
    bool fault_spankey = pdf_fault("spankey");
    bool fault_idleaf = pdf_fault("idleaf");
    NamedPage *named = xmalloc((npages + 1) * sizeof *named);         /* the pages with destinations or links that name one */
    size_t nnamed = 0;
    for (size_t i = 0; i < p->count; ++i) {
        PdfItem *it = p->items[i];
        if (it->kind != PI_PAGE) {
            continue;
        }
        pageno += 1;
        PageEnt *e = &cache->pages[page_entry[pageno - 1]];
        if (e->item != it && !pdf_item_equal(e->item, it)) {
            tex_fatal(s, "This can't happen (page content not serialised)");
        }
        IdMark page_start = id_mark(&w);
        if (pageno == 1) {
            w.head_end = page_start;
        }
        size_t cobj = pdf_open_next_object(&w);
        if (cobj != cnum[pageno - 1]) {
            tex_fatal(s, "This can't happen (page object number)");
        }
        e->used = true;
        pdf_blob(&w, e->body, e->len, e->digest);
        PageSpanKey key;
        key.cobj = cobj;
        key.dobj = dnum[pageno - 1];
        key.cont = annot_cont[pageno - 1];
        key.pages = pages_num;
        key.R = R;
        key.nfont = nfont;
        key.font_order = font_order;
        key.font_num = font_num;
        key.font_obj = font_obj;
        key.mark = mark;
        key.pageno = pageno;
        key.fault_spankey = fault_spankey;
        bool had_leaf = e->leaf_valid;
        uint8_t old_leaf[16];
        memcpy(old_leaf, e->leaf, 16);
        bool copied = page_span(s, &w, e, it, &key);
        /* the page's leaf of the /ID: kept with a copied span, made again with a span written */
        IdMark page_end = id_mark(&w);
        size_t leaf_bytes = id_range_length(page_start, page_end);
        w.id_page_bytes += leaf_bytes;
        bool leaf_kept = copied && e->leaf_valid;
        if (!copied && had_leaf && fault_idleaf) {
            memcpy(e->leaf, old_leaf, 16);      /* (fault: the leaf of the span before is kept) */
            e->leaf_valid = true;
            leaf_kept = true;
        }
        if (!leaf_kept) {
            id_page_leaf(&w, page_start, page_end, e->leaf);
            e->leaf_valid = true;
            w.id_page_hashed += leaf_bytes;
        }
        w.leaves = xgrow(w.leaves, &w.leaves_cap, w.nleaves + 1, sizeof *w.leaves, npages);
        memcpy(w.leaves[w.nleaves], e->leaf, 16);
        w.nleaves += 1;
        /* the destinations of the page and the names its links go to (the links were checked when the span was written) */
        const struct PdfItemNames *names = item_names(it);
        if (names->bad_link) {
            tex_fatal(s, "This can't happen (link text)");
        }
        if (names->ndests + names->nlinks > 0) {
            named[nnamed].page = pageno;
            named[nnamed].item = it;
            named[nnamed].names = names;
            named[nnamed].entry = e;
            nnamed += 1;
        }
    }
    free(page_entry);
    free(mark);
    w.tail_start = id_mark(&w);
    write_extras(s, &w, R, catalog_num, pages_num, info_num, dnum, named, nnamed, level, emit, &defs, font_num, nfont, font_order, font_obj,
                 &figs);
    free(emit);
    last_defs_free(&defs);
    free(named);
    /* the /ID (see "the /ID"), then the cross-reference table */
    {
        long xref = (long)pdf_pos(&w);
        uint8_t digest[16];
        id_digest(cache, &w, id_mark(&w), st, digest);
        strbuf_printf(&w.out, "xref\n0 %zu\n0000000000 65535 f \n", w.nmax + 1);
        xref_entries(&w.out, w.x, w.nmax);
        char hex[33];
        for (int i = 0; i < 16; ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        strbuf_printf(&w.out, "trailer\n<<\n/Size %zu\n/Root %zu 0 R\n/Info %zu 0 R\n/ID [<%s> <%s>]\n", w.nmax + 1, catalog_num, info_num, hex, hex);
        for (size_t i = 0; i < p->count; ++i)
            if (p->items[i]->kind == PI_TRAILER) { strbuf_append_bytes(&w.out, p->items[i]->text, p->items[i]->ntext); put(&w.out, "\n"); }
        strbuf_printf(&w.out, ">>\nstartxref\n%ld\n%%%%EOF\n", xref);
    }
    free(font_num); free(font_order); free(font_obj); free(font_share); free(cnum); free(dnum); free(annot_cont);
    fonts_plan_free(&fp);
    figure_fonts_free(&figs);
    free(font_entry);
    cache_sweep(cache);
    st->memo_entries = (long)cache->nmemo;
    st->memo_bytes = cache->memo_bytes;
    st->memo_budget = memo_budget(cache);
    st->memo_evicted = cache->memo_evicted;
    st->memo_refused = cache->memo_refused;
    st->bytes = pdf_pos(&w);
    st->ms_serialise = now_ms() - t0 - st->ms_compress;
    *wp = w;
    if (far_failed) {
        asm_free(wp);
        return false;
    }
    return true;
}

/* Writes an assembled file to `path` (a temporary file, then a rename, so that a reader sees the old file or the new one). Returns
 * false, with errno set and the old file left alone, when it could not be written. */
static bool assembled_write(Pdf *w, PdfStats *st, const char *path) {
    double t0 = now_ms();
    size_t niov = 2 * w->nins + 1;
    struct iovec *iov = xmalloc(niov * sizeof *iov);
    size_t k = 0;
    size_t at = 0;
    for (size_t i = 0; i < w->nins; ++i) {
        iov[k] = (struct iovec){w->out.data + at, w->ins[i].at - at};
        k += 1;
        iov[k] = (struct iovec){(void *)w->ins[i].p, w->ins[i].n};
        k += 1;
        at = w->ins[i].at;
    }
    iov[k] = (struct iovec){w->out.data + at, w->out.length - at};
    k += 1;
    char *tmp = xmalloc(strlen(path) + 8);
    sprintf(tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = fd >= 0;
    if (ok) {
        size_t i = 0;
        while (ok && i < k) {
            if (iov[i].iov_len == 0) {
                i += 1;
                continue;
            }
            size_t n = k - i;
            if (n > 1000) {
                n = 1000;               /* (IOV_MAX is at least 1024) */
            }
            ssize_t got = writev(fd, iov + i, (int)n);
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            size_t left = (size_t)got;
            while (i < k && left >= iov[i].iov_len) {
                left -= iov[i].iov_len;
                i += 1;
            }
            if (left > 0 && i < k) {
                iov[i].iov_base = (char *)iov[i].iov_base + left;
                iov[i].iov_len -= left;
            }
        }
        double t1 = now_ms();
        st->ms_write = t1 - t0;
        if (close(fd) != 0) {
            ok = false;
        }
        if (ok && rename(tmp, path) != 0) {
            ok = false;
        }
        if (!ok) {
            int saved = errno;
            unlink(tmp);                /* (a temporary file that may not exist: what failed is the write, said by the caller) */
            errno = saved;
        }
        st->ms_rename = now_ms() - t1;
    }
    free(tmp);
    free(iov);
    return ok;
}

static void view_disk_written(TexState *s);

/* The bytes of an assembled file, joined (paranoid mode only). */
static void asm_join(const Pdf *w, StrBuf *out) {
    size_t at = 0;
    for (size_t i = 0; i < w->nins; ++i) {
        strbuf_append_bytes(out, w->out.data + at, w->ins[i].at - at);
        strbuf_append_bytes(out, w->ins[i].p, w->ins[i].n);
        at = w->ins[i].at;
    }
    strbuf_append_bytes(out, w->out.data + at, w->out.length - at);
}

/* NUTEX_PARANOID (roadmap 5.77): a file assembled from the writer's cache (pages, spans, fonts, CMaps, the stream memo, the /ID's
 * leaves, the blocks after the pages, the sorted names) is compared byte for byte with the same file assembled afresh, with an empty
 * cache that is then dropped. False (nothing compared) when the far store refused a page read back for it (5.87). */
static bool asm_check_afresh(TexState *s, const Pdf *w, const AssembleView *view) {
    const char *e = getenv("NUTEX_PARANOID");
    if (e == NULL || *e == 0 || strcmp(e, "0") == 0) {
        return true;
    }
    struct PdfState *p = s->pdf;
    struct PdfCache *kept = p->cache;
    int saved_digits = num_digits;
    p->cache = NULL;
    Pdf fresh;
    PdfStats st;
    bool made = pdf_assemble(s, &fresh, &st, view);
    struct PdfCache *scratch = p->cache;
    p->cache = kept;
    num_digits = saved_digits;
    if (!made) {
        cache_free(scratch);
        if (store_broken()) {
            /* a far page read back afresh was refused (said): the file is not written, and the build is made again cold (5.87) */
            return false;
        }
        tex_fatal(s, "This can't happen (a file assembled afresh could not be made)");
    }
    StrBuf a = {0};
    StrBuf b = {0};
    asm_join(w, &a);
    asm_join(&fresh, &b);
    asm_free(&fresh);                       /* (its blobs point into the scratch cache: freed first) */
    cache_free(scratch);
    size_t differ = 0;
    while (differ < a.length && differ < b.length && a.data[differ] == b.data[differ]) {
        differ += 1;
    }
    bool same = a.length == b.length && differ == a.length;
    strbuf_free(&a);
    strbuf_free(&b);
    if (!same) {
        tex_fatal(s, "This can't happen (the PDF assembled from the writer's cache differs from one assembled afresh at byte %zu)", differ);
    }
    return true;
}

bool pdf_write_file(TexState *s, const char *path, size_t *bytes) {
    Pdf w;
    PdfStats st;
    if (bytes) *bytes = 0;
    if (!pdf_assemble(s, &w, &st, NULL)) return false;
    if (!asm_check_afresh(s, &w, NULL)) {
        asm_free(&w);
        return false;
    }
    bool ok = assembled_write(&w, &st, path);
    asm_give_buffers(&w, s->pdf->cache);
    asm_free(&w);
    if (bytes) *bytes = st.bytes;
    s->pdf->stats = st;
    if (ok) {
        view_disk_written(s);
    }
    return ok;
}

void pdf_last_stats(const TexState *s, PdfStats *out) {
    if (s->pdf) *out = s->pdf->stats; else memset(out, 0, sizeof *out);
}

/* ---- the pages a `nutex serve` client shows (docs/nutex.md, "The serve protocol"; roadmap 5.67) ----
 *
 * The client names the pages it shows (`view FIRST LAST`). While a pass executes, a page of that range that is shipped and differs
 * from what the client has (the page of the PDF on disk when the build began, or the last page file sent in this build) is written
 * as a PDF of its own, STEM.page-N.pdf next to the document's, recorded (pagefiles.c: removed when no server serves it), and named
 * on stdout at once. When the build is over, `pages keep=K pdf=P` says whether every page file sent in it shows its page as the PDF
 * on disk now has it (K) and whether that PDF was written during the build (P).
 *
 * Only a page of a pass that may still be committed is sent (tex.h, job_may_commit): once the pass has met an error that fails the
 * build (any error; under --draft, any but an undefined control sequence), nothing more is sent, for the build writes no PDF and its
 * pages are not the document's. A page sent before the error differs from the PDF on disk, so the build ends with `pages keep=0`,
 * and the client shows the PDF on disk again: the client never goes on showing a page of a build that was not committed.
 *
 * This is output only: the engine never reads it, and the document's file is assembled from the same items whatever is shown. It
 * lives outside the TeX state (a cold build makes a new state; the client and the file on disk stay), and is listed with the other
 * state outside cells at the top of record.c. A page file is made on the main thread, inside the \shipout that shipped the page: the
 * writer reads the engine's fonts and cells, which the main thread goes on changing once the page is out; its streams are deflated
 * on the writer's threads as the document's are. */

enum { VIEW_PAGES_MAX = 32 };

/* A page as the client sees it: the page's item and the last definitions (at the time) of the objects, forms and images it refers
 * to, whose contents a reference shows. Two are the same when their items are equal one by one. */
typedef struct {
    PdfItem *page;                  /* retained; NULL: no page */
    PdfItem **deps;                 /* retained; a NULL entry: a number not defined */
    size_t ndeps;
} ViewPage;

typedef struct PageView {
    char *stem;                     /* the document's PDF path without ".pdf" */
    long first, last;               /* the pages shown (1 is the first page of the file), or 0 and 0: none */
    PdfItem **disk;                 /* the items the PDF on disk was last written from by this process (retained; when disk_known) */
    size_t ndisk, ndisk_pages;
    bool disk_known;
    const TexState *disk_state;     /* the state whose items `disk` holds (its font numbers are that state's) */
    bool disk_indexed;              /* derived from `disk` when first needed: its last definitions and where its pages are */
    LastDefs disk_defs;
    size_t *disk_page_at;
    bool disk_written;              /* the PDF was written (or removed) during the build in progress */
    ViewPage shown[VIEW_PAGES_MAX]; /* page first + k as the client has it */
    bool sent[VIEW_PAGES_MAX];      /* a page file was sent for it during the build in progress */
    bool live;                      /* a pass is executing (pdf_view_run) */
    int pass;                       /* the passes begun in the build in progress */
    struct PdfCache *cache;         /* the writer's cache for the page files, of state cache_state */
    const TexState *cache_state;
    bool glyphs;                    /* the client asked for glyph pages (`view FIRST LAST glyphs`, glyphs.c) */
    bool carry;                     /* the last build was a lazy build discarded (roadmap 5.84): `shown` and `sent` go on into the next */
} PageView;

static void view_page_clear(ViewPage *v) {
    pdf_item_release(v->page);
    for (size_t i = 0; i < v->ndeps; ++i) {
        pdf_item_release(v->deps[i]);
    }
    free(v->deps);
    memset(v, 0, sizeof *v);
}

static bool view_item_same(const PdfItem *a, const PdfItem *b) {
    if (a == b) {
        return true;
    }
    if (a == NULL || b == NULL) {
        return false;
    }
    return pdf_item_equal(a, b);
}

static bool view_page_equal(const ViewPage *a, const ViewPage *b) {
    if (!view_item_same(a->page, b->page)) {
        return false;
    }
    if (a->ndeps != b->ndeps) {
        return false;
    }
    for (size_t i = 0; i < a->ndeps; ++i) {
        if (!view_item_same(a->deps[i], b->deps[i])) {
            return false;
        }
    }
    return true;
}

/* The page `page` among `items` (count of them), with what it needs in a file of its own as `defs` (made from `items`) finds it. */
static void view_page_make(ViewPage *v, PdfItem *const *items, size_t count, PdfItem *page, const LastDefs *defs) {
    memset(v, 0, sizeof *v);
    v->page = pdf_item_retain(page);
    bool *seen = xcalloc(count + 1, sizeof *seen);
    size_t *found = xmalloc((count + 1) * sizeof *found);
    size_t nfound = page_needs(defs, items, count, page, seen, found);
    v->deps = xcalloc(nfound + 1, sizeof *v->deps);
    for (size_t i = 0; i < nfound; ++i) {
        v->deps[i] = pdf_item_retain(items[found[i]]);
    }
    v->ndeps = nfound;
    free(found);
    free(seen);
}

static void view_disk_forget(PageView *v) {
    for (size_t i = 0; i < v->ndisk; ++i) {
        pdf_item_release(v->disk[i]);
    }
    free(v->disk);
    v->disk = NULL;
    v->ndisk = 0;
    v->ndisk_pages = 0;
    v->disk_known = false;
    v->disk_state = NULL;
    if (v->disk_indexed) {
        last_defs_free(&v->disk_defs);
        free(v->disk_page_at);
        v->disk_page_at = NULL;
        v->disk_indexed = false;
    }
}

/* The document's PDF has just been written from the items of s: they are what the client finds on disk. Only the list is kept here
 * (a copy, retained: a few microseconds for hundreds of pages); what a page refers to is worked out when a view needs it. */
static void view_disk_written(TexState *s) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    struct PdfState *p = s->pdf;
    view_disk_forget(v);
    v->disk = xmalloc((p->count + 1) * sizeof *v->disk);
    for (size_t i = 0; i < p->count; ++i) {
        v->disk[i] = pdf_item_retain(p->items[i]);
    }
    v->ndisk = p->count;
    v->ndisk_pages = p->pages;
    v->disk_known = true;
    v->disk_state = s;
    v->disk_written = true;
}

bool pdf_view_disk_is(const TexState *s) {
    const PageView *v = g_view;
    if (v == NULL || !v->disk_known || v->disk_state != s || s->pdf == NULL) {
        return false;
    }
    const struct PdfState *p = s->pdf;
    if (v->ndisk != p->count || v->ndisk_pages != p->pages) {
        return false;
    }
    for (size_t i = 0; i < p->count; ++i) {
        if (v->disk[i] != p->items[i]) {
            return false;
        }
    }
    return true;
}

void pdf_view_disk_adopt(TexState *s) {
    PageView *v = g_view;
    if (v == NULL || s->pdf == NULL) {
        return;
    }
    bool written = v->disk_written;
    view_disk_written(s);
    v->disk_written = written;          /* (whether a build in progress wrote it: none is, between builds) */
}

void pdf_view_disk_carry(const TexState *s) {
    PageView *v = g_view;
    if (v == NULL || !v->disk_known || v->disk_state != s) {
        return;
    }
    v->disk_state = NULL;
}

void pdf_view_disk_carried(TexState *s) {
    PageView *v = g_view;
    if (v == NULL || !v->disk_known || v->disk_state != NULL) {
        return;
    }
    v->disk_state = s;
}

/* Page n (from 1) of the PDF on disk, made into `out`; no page when it is not known or has fewer pages. */
static void view_disk_page(PageView *v, long n, ViewPage *out) {
    memset(out, 0, sizeof *out);
    if (!v->disk_known || n < 1 || n > (long)v->ndisk_pages) {
        return;
    }
    if (!v->disk_indexed) {
        last_defs_build(&v->disk_defs, v->disk, v->ndisk);
        v->disk_page_at = xmalloc((v->ndisk_pages + 1) * sizeof *v->disk_page_at);
        size_t pages = 0;
        for (size_t i = 0; i < v->ndisk; ++i) {
            if (v->disk[i]->kind != PI_PAGE) {
                continue;
            }
            if (pages >= v->ndisk_pages) {
                fputs("NuTeX: this can't happen (page count of the view)\n", stderr);
                abort();
            }
            v->disk_page_at[pages] = i;
            pages += 1;
        }
        v->disk_indexed = true;
    }
    view_page_make(out, v->disk, v->ndisk, v->disk[v->disk_page_at[n - 1]], &v->disk_defs);
}

/* A page as a page file shows it: the same page without its annotations and destinations (links and named places lead into the
 * rest of the document, which the file does not have). */
static PdfItem *view_page_item(const PdfItem *page) {
    PdfItem *c = pdf_item_new(PI_PAGE);
    c->width = page->width;
    c->height = page->height;
    c->h_origin = page->h_origin;
    c->v_origin = page->v_origin;
    c->compress = page->compress;
    c->minor = page->minor;
    memcpy(c->count, page->count, sizeof c->count);
    c->attr_off = page->attr_off;
    c->attr_len = page->attr_len;
    c->res_off = page->res_off;
    c->res_len = page->res_len;
    c->digits = page->digits;
    if (page->ntext > 0) {
        pdf_item_text(c, page->text, page->ntext);
    }
    for (size_t k = 0; k < page->nops; ++k) {
        const POp *op = PDF_OP(page, k);
        if (op->kind == PO_ANNOT || op->kind == PO_DEST) {
            continue;
        }
        POp *to = pdf_item_op(c);
        *to = *op;
    }
    return c;
}

static char *view_path(const PageView *v, long n) {
    size_t cap = strlen(v->stem) + 32;
    char *path = xmalloc(cap);
    snprintf(path, cap, "%s.page-%ld.pdf", v->stem, n);
    return path;
}

/* The items a page file is made from, put in `list` (room for the document's items and the disk's, and one): for the page that is
 * item end - 1 of the document's list, what the document has shipped before the page that a file of one page can use (objects, forms, images, font map lines and glyph names), then the
 * page, the last. An object, form or image that the document has not defined (yet) and the PDF on disk defines comes first, from
 * the disk's items: pgf reserves the object of its graphics states (opacity) and fills it at the end of the document, after the
 * pages that name it, so the previous build's is the one there is; a definition of the document's comes after it and is the one
 * used. Returns how many. The items are borrowed: the document's list and the view's record of the disk hold them. */
static size_t view_items(const PageView *v, const struct PdfState *p, size_t end, PdfItem **list) {
    size_t nlist = 0;
    if (v->disk_known && v->ndisk > 0) {
        LastDefs now;
        last_defs_build(&now, p->items, end);
        for (size_t i = 0; i < v->ndisk; ++i) {
            PdfItem *it = v->disk[i];
            if (last_def_kind(it->kind) < 0) {
                continue;
            }
            if (last_def(&now, it->kind, it->num) >= 0) {
                continue;
            }
            list[nlist] = it;
            nlist += 1;
        }
        last_defs_free(&now);
    }
    for (size_t i = 0; i + 1 < end; ++i) {
        PdfItem *it = p->items[i];
        switch (it->kind) {
        case PI_OBJ:
        case PI_XFORM:
        case PI_XIMAGE:
        case PI_MAP:
        case PI_GLYPHUNI:
        case PI_FONTATTR:
            list[nlist] = it;
            nlist += 1;
            break;
        case PI_PAGE:
        case PI_INFO:
        case PI_CATALOG:
        case PI_OUTLINE:
        case PI_NAMES:
        case PI_TRAILER:
            break;
        }
    }
    list[nlist] = p->items[end - 1];
    nlist += 1;
    return nlist;
}

/* Writes page n to `path` as a file of its own, from `list` (view_items, the page last): assembled by the document's writer with the
 * view's own cache, the page without its annotations and destinations. The document's list, page count and cache are put back as
 * they were. Returns false (said on stderr) when it could not be written. */
static bool view_write_page(TexState *s, long n, const char *path, PdfItem **list, size_t nlist) {
    PageView *v = g_view;
    struct PdfState *p = s->pdf;
    PdfItem *shown = list[nlist - 1];
    PdfItem *page = view_page_item(shown);
    list[nlist - 1] = page;
    if (v->cache_state != s) {
        cache_free(v->cache);
        v->cache = NULL;
        v->cache_state = s;
    }
    PdfItem **saved_items = p->items;
    size_t saved_count = p->count;
    size_t saved_cap = p->cap;
    size_t saved_pages = p->pages;
    struct PdfCache *saved_cache = p->cache;
    int saved_digits = num_digits;
    p->items = list;
    p->count = nlist;
    p->cap = nlist;
    p->pages = 1;
    p->cache = v->cache;
    Pdf w;
    PdfStats st;
    AssembleView view = { (size_t)(n - 1) };
    bool made = pdf_assemble(s, &w, &st, &view);
    if (made) {
        if (!asm_check_afresh(s, &w, &view)) {
            asm_free(&w);
            made = false;
        }
    }
    v->cache = p->cache;
    p->items = saved_items;
    p->count = saved_count;
    p->cap = saved_cap;
    p->pages = saved_pages;
    p->cache = saved_cache;
    num_digits = saved_digits;
    list[nlist - 1] = shown;
    pdf_item_release(page);
    if (!made) {
        return false;
    }
    bool ok = assembled_write(&w, &st, path);
    if (!ok) {
        fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
    } else {
        pagefiles_written(path);    /* (recorded before the client is told: removed when no server serves it) */
    }
    asm_give_buffers(&w, v->cache);
    asm_free(&w);
    return ok;
}

/* Page n, item end - 1 of the document's list, has been shipped while a pass executes: sent to the client when it is shown and differs
 * from what the client has. */
static void view_offer(TexState *s, long n, size_t end) {
    PageView *v = g_view;
    struct PdfState *p = s->pdf;
    if (!v->live || v->first == 0 || n < v->first || n > v->last) {
        return;
    }
    if (!job_may_commit(s)) {
        return;                             /* (the build will fail: its pages are not shown, and `pages keep=0` takes back those sent) */
    }
    size_t k = (size_t)(n - v->first);
    PdfItem **list = xmalloc((end + v->ndisk + 1) * sizeof *list);
    size_t nlist = view_items(v, p, end, list);
    LastDefs defs;
    last_defs_build(&defs, list, nlist);
    ViewPage now;
    view_page_make(&now, list, nlist, list[nlist - 1], &defs);
    last_defs_free(&defs);
    if (view_page_equal(&now, &v->shown[k])) {
        view_page_clear(&now);
        free(list);
        return;
    }
    if (!pdf_item_need(list[nlist - 1])) {
        view_page_clear(&now);
        free(list);
        return;                             /* (a far page that cannot be read back: said; the session is dropped after the build) */
    }
    if (v->glyphs) {
        /* glyph pages (roadmap 5.75): the page as glyphs, or its PDF below when it holds what they cannot express */
        char *glyph_path = NULL;
        GlyphsResult sent = glyphs_page_send(s, list[nlist - 1], v->stem, n, &glyph_path);
        switch (sent) {
        case GLYPHS_SENT:
            free(list);
            view_page_clear(&v->shown[k]);
            v->shown[k] = now;
            v->sent[k] = true;
            printf("glyphs n=%ld pass=%d file=%s\n", n, v->pass, glyph_path);
            if (fflush(stdout) != 0) {
                fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
            }
            free(glyph_path);
            return;
        case GLYPHS_FAILED:
            free(list);
            view_page_clear(&now);
            return;
        case GLYPHS_FALLBACK:
            break;
        }
    }
    char *path = view_path(v, n);
    bool wrote = view_write_page(s, n, path, list, nlist);
    free(list);
    if (!wrote) {
        free(path);
        view_page_clear(&now);
        return;
    }
    view_page_clear(&v->shown[k]);
    v->shown[k] = now;
    v->sent[k] = true;
    printf("page n=%ld pass=%d file=%s\n", n, v->pass, path);
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
    free(path);
}

/* pdf_push has put a page (the last item) into the list. */
static void view_shipped(TexState *s) {
    struct PdfState *p = s->pdf;
    view_offer(s, (long)p->pages, p->count);
}

/* The view changed while a pass executes (a lazy build paused or finishing, roadmap 5.84): every page of the new range shipped so far
 * is offered as if it had just been shipped, so that the client gets those that differ from what it has. */
void pdf_view_sync(TexState *s) {
    PageView *v = g_view;
    if (v == NULL || !v->live || v->first == 0 || s->pdf == NULL) {
        return;
    }
    struct PdfState *p = s->pdf;
    long n = 0;
    for (size_t i = 0; i < p->count; ++i) {
        if (p->items[i]->kind != PI_PAGE) {
            continue;
        }
        n += 1;
        if (n > v->last) {
            break;
        }
        if (n < v->first) {
            continue;
        }
        view_offer(s, n, i + 1);
    }
}

long pdf_view_first(void) {
    if (g_view == NULL) {
        return 0;
    }
    return g_view->first;
}

long pdf_view_last(void) {
    if (g_view == NULL) {
        return 0;
    }
    return g_view->last;
}

PdfItem *const *pdf_view_disk_items(size_t *count) {
    *count = 0;
    if (g_view == NULL || !g_view->disk_known) {
        return NULL;
    }
    *count = g_view->ndisk;
    return g_view->disk;
}

void pdf_view_open(const char *pdf_path) {
    if (pdf_path == NULL || g_view != NULL) {
        return;
    }
    PageView *v = xcalloc(1, sizeof *v);
    size_t length = strlen(pdf_path);
    if (length > 4 && strcmp(pdf_path + length - 4, ".pdf") == 0) {
        length -= 4;
    }
    v->stem = xmalloc(length + 1);
    memcpy(v->stem, pdf_path, length);
    v->stem[length] = 0;
    g_view = v;
}

/* The pages shown become first to last (0 and 0: none). What the client has of a page that stays in the range stays; a page that
 * comes into it is the page of the PDF on disk, which the client shows (pdf_view_build_begin makes them so again at the start of a
 * build, unless the build carries on from a discarded one, roadmap 5.84). */
static void view_range(PageView *v, long first, long last) {
    ViewPage shown[VIEW_PAGES_MAX];
    bool sent[VIEW_PAGES_MAX];
    memset(shown, 0, sizeof shown);
    memset(sent, 0, sizeof sent);
    for (size_t k = 0; k < VIEW_PAGES_MAX; ++k) {
        if (first == 0) {
            break;
        }
        long n = first + (long)k;
        if (n > last) {
            break;
        }
        if (v->first != 0 && n >= v->first && n <= v->last) {
            size_t old = (size_t)(n - v->first);
            shown[k] = v->shown[old];
            sent[k] = v->sent[old];
            memset(&v->shown[old], 0, sizeof v->shown[old]);
            v->sent[old] = false;
        } else {
            view_disk_page(v, n, &shown[k]);
        }
    }
    for (size_t k = 0; k < VIEW_PAGES_MAX; ++k) {
        view_page_clear(&v->shown[k]);
        v->shown[k] = shown[k];
        v->sent[k] = sent[k];
    }
    v->first = first;
    v->last = last;
}

bool pdf_view_set(long first, long last, bool glyphs, char *error, size_t error_cap) {
    if (g_view == NULL) {
        snprintf(error, error_cap, "needs a PDF to write (-o)");
        return false;
    }
    if (first == 0 && last == 0) {
        view_range(g_view, 0, 0);
        g_view->glyphs = false;
        return true;
    }
    if (first < 1 || last < first) {
        snprintf(error, error_cap, "the pages must be FIRST LAST with 1 <= FIRST <= LAST");
        return false;
    }
    if (last - first >= VIEW_PAGES_MAX) {
        snprintf(error, error_cap, "at most %d pages", (int)VIEW_PAGES_MAX);
        return false;
    }
    view_range(g_view, first, last);
    g_view->glyphs = glyphs;
    return true;
}

void pdf_view_build_begin(void) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    v->pass = 0;
    v->live = false;
    if (v->carry) {
        return;             /* (the client shows what the discarded build sent: roadmap 5.84) */
    }
    v->disk_written = false;
    for (size_t k = 0; k < VIEW_PAGES_MAX; ++k) {
        view_page_clear(&v->shown[k]);
        v->sent[k] = false;
        if (v->first == 0) {
            continue;
        }
        long n = v->first + (long)k;
        if (n > v->last) {
            continue;
        }
        view_disk_page(v, n, &v->shown[k]);
    }
}

void pdf_view_run(bool live) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    if (live) {
        v->pass += 1;
    }
    v->live = live;
}

void pdf_view_build_end(const char *pdf_path, bool discarded) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    v->live = false;
    if (discarded) {
        /* a lazy build discarded (roadmap 5.84): no `pages` line; the client goes on showing the page files it was sent, and the next
         * build carries on from them. The PDF on disk is the one it was when the discarded build began. */
        v->carry = true;
        return;
    }
    v->carry = false;
    struct stat info;
    if (stat(pdf_path, &info) != 0) {
        if (errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot look at %s: %s\n", pdf_path, strerror(errno));
            view_disk_forget(v);            /* (what is on disk is not known: nothing is said to be on it) */
        } else if (!v->disk_known || v->ndisk_pages > 0) {
            /* a build that shipped nothing removed the file, as a cold run leaves none */
            bool was_there = v->disk_known;
            view_disk_forget(v);
            v->disk_known = true;
            if (was_there) {
                v->disk_written = true;
            }
        }
    }
    if (v->first == 0) {
        return;
    }
    bool keep = true;
    for (size_t k = 0; k < VIEW_PAGES_MAX; ++k) {
        if (!v->sent[k]) {
            continue;
        }
        long n = v->first + (long)k;
        ViewPage disk;
        view_disk_page(v, n, &disk);
        if (disk.page == NULL || !view_page_equal(&v->shown[k], &disk)) {
            keep = false;
        }
        view_page_clear(&disk);
    }
    int keep_flag = 0;
    if (keep) {
        keep_flag = 1;
    }
    int pdf_flag = 0;
    if (v->disk_written) {
        pdf_flag = 1;
    }
    printf("pages keep=%d pdf=%d\n", keep_flag, pdf_flag);
}

void pdf_view_close(void) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    glyphs_close();                 /* (the files sent are removed by pagefiles_end) */
    for (size_t k = 0; k < VIEW_PAGES_MAX; ++k) {
        view_page_clear(&v->shown[k]);
    }
    view_disk_forget(v);
    cache_free(v->cache);
    free(v->stem);
    free(v);
    g_view = NULL;
}

/* (pdf_free) The state s is going: the view's cache and its record of the disk are of its items and font numbers. */
static void view_state_gone(const TexState *s) {
    PageView *v = g_view;
    if (v == NULL) {
        return;
    }
    glyphs_state_gone(s);
    if (v->cache_state == s) {
        cache_free(v->cache);
        v->cache = NULL;
        v->cache_state = NULL;
    }
    if (v->disk_state == s) {
        view_disk_forget(v);
    }
}

/* ---- the pdfTeX extensions that put something in the PDF (M8) ---- */

/* A fatal error naming the primitive (or "setup"): pdfTeX's pdf_error, or XeTeX's in a Unicode document, which says "Error". */
void pdf_fatal_error(TexState *s, const char *where, const char *text) {
    if (s->unicode) {
        print_err(s, "Error (");
    } else {
        print_err(s, "pdfTeX error (");
    }
    if (where[0] == '\\') print_esc_lit(s, where + 1); else print_str(s, where);
    print_str(s, "): ");
    print_str(s, text);
    print_char(s, '.');
    show_context(s);
    s->failed = true;
    s->exit_status = 1;
    history_at_least(s, HISTORY_FATAL);
    print_ln(s);
    print_ln(s);
    longjmp(s->jump, 1);
}

/* A warning without a primitive name: the line is ended first (a blank line when it was already ended, as in pdfTeX's log), the warning
 * stands on a line of its own. `where` is "\\pdfinfo" and the like, or NULL for the warnings that name the program. */
void pdf_warn(TexState *s, bool prepend_nl, const char *where, const char *text_before, const char *esc_name, const char *text_after) {
    print_ln(s);
    if (prepend_nl) print_ln(s);
    if (where && !where[0]) print_str(s, "pdfTeX warning: ");        /* the warnings that name nothing */
    else if (where) {
        print_str(s, "pdfTeX warning (");
        print_esc_lit(s, where[0] == '\\' ? where + 1 : where);
        print_str(s, "): ");
    } else print_str(s, "pdfTeX warning: pdftex: ");
    print_str(s, text_before);
    if (esc_name) print_esc_lit(s, esc_name);
    print_str(s, text_after);
    print_ln(s);
    history_at_least(s, HISTORY_WARNING);
}

static void pdf_warn_text_only(TexState *s, const char *where, const char *text) { pdf_warn(s, false, where, text, NULL, ""); }

/* Adds an entry to the glyph table: an item of the output, shipped (recorded and replayed) like \pdfinfo, which the writer reads when
 * it writes the fonts. A format that is being made takes the items with it (pdf_glyph_table_fold, at the dump). An empty value stands
 * for a name with no text. */
static void glyph_table_add(TexState *s, const StrBuf *name, const char *value) {
    PdfItem *item = pdf_item_new(PI_GLYPHUNI);
    pdf_item_text(item, name->data, name->length);
    pdf_item_text(item, (const uint8_t *)value, strlen(value) + 1);
    pdf_ship(s, item);
}

/* The glyph table of a format that is about to be dumped: the map the format was loaded with, then the entries the run has given. */
void pdf_glyph_table_fold(TexState *s, StrBuf *out) {
    for (size_t i = 0; i < s->glyph_map.length; ++i) {
        strbuf_append(out, s->glyph_map.data[i]);
    }
    if (s->pdf == NULL) {
        return;
    }
    for (size_t k = 0; k < s->pdf->count; ++k) {
        const PdfItem *item = s->pdf->items[k];
        if (item->kind != PI_GLYPHUNI) {
            continue;
        }
        for (size_t i = 0; i < item->ntext; ++i) {
            strbuf_append(out, item->text[i]);
        }
    }
}

/* \pdfglyphtounicode{name}{codes}: one entry of the glyph table (see the ToUnicode CMaps above). An entry pdfTeX does not accept is a
 * warning and is not kept. */
static void pdf_glyph_to_unicode_command(TexState *s) {
    TokList *parts[2];
    StrBuf *texts[2];
    for (int k = 0; k < 2; ++k) {
        parts[k] = scan_toks(s, false, true);
        texts[k] = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = texts[k];
        token_show(s, parts[k]);
        s->capture = saved;
        toklist_release(parts[k]);
        strbuf_append(texts[k], 0);
    }
    const char *name = (const char *)texts[0]->data;
    const char *value = (const char *)texts[1]->data;
    GlyphValueStatus status = GLYPH_VALUE_INVALID;
    if (name[0] != 0 && strlen(name) + 1 == texts[0]->length && strlen(value) + 1 == texts[1]->length) {
        status = glyph_value_check(value);
    }
    if (status == GLYPH_VALUE_INVALID) {
        StrBuf message = {0};
        strbuf_append_text(&message, "ToUnicode: invalid parameter(s): `");
        strbuf_append_text(&message, name);
        strbuf_append_text(&message, "' => `");
        strbuf_append_text(&message, value);
        strbuf_append_text(&message, "'");
        strbuf_append(&message, 0);
        pdf_warn(s, true, NULL, (const char *)message.data, NULL, "");
        strbuf_free(&message);
    } else if (status == GLYPH_VALUE_OUT_OF_RANGE) {
        char number_text[32];
        snprintf(number_text, sizeof number_text, "%lX", glyph_value_first_number(value));
        StrBuf message = {0};
        strbuf_append_text(&message, "ToUnicode: value out of range [0,10FFFF]: ");
        strbuf_append_text(&message, number_text);
        strbuf_append(&message, 0);
        pdf_warn(s, true, NULL, (const char *)message.data, NULL, "");
        strbuf_free(&message);
    }
    if (status == GLYPH_VALUE_OUT_OF_RANGE) {
        glyph_table_add(s, texts[0], "");
    }
    if (status == GLYPH_VALUE_OK) {
        glyph_table_add(s, texts[0], value);
    }
    for (int k = 0; k < 2; ++k) {
        sb_free(s, texts[k]);
    }
}

/* \pdffontattr<font>{attributes} and \pdfnobuiltintounicode<font>: an item of the output (PI_FONTATTR), shipped like \pdfinfo, that
 * the writer reads when it writes the font dictionaries at the end of the job (font_attributes). pdfTeX keeps the last attributes given
 * for a font; the writer does the same with the items in order. */
static void pdf_font_attr_command(TexState *s, bool nobuiltin) {
    const char *name = "\\pdffontattr";
    if (nobuiltin) {
        name = "\\pdfnobuiltintounicode";
    }
    if ((long)cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0) {
        pdf_fatal_error(s, name, "not allowed in DVI mode (\\pdfoutput <= 0)");
    }
    scan_font_ident(s);
    long font = s->cur_val;
    if (font == 0) {
        pdf_fatal_error(s, "font", "invalid font identifier");
    }
    PdfItem *item = pdf_item_new(PI_FONTATTR);
    item->num = font;
    if (nobuiltin) {
        item->flags = 1;
        pdf_ship(s, item);
        return;
    }
    TokList *list = scan_toks(s, false, true);
    StrBuf *text = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = text;
    token_show(s, list);
    s->capture = saved;
    toklist_release(list);
    item->flags = 0;
    pdf_item_text(item, text->data, text->length);
    sb_free(s, text);
    pdf_ship(s, item);
}

/* A batch is stored in delivery order. The fitted recurrence and its seed
 * series were checked against the oracle's raw draws (roadmap 5.19). */
enum { RANDOM_BATCH = 55, RANDOM_MODULUS = 268435456 };

static void random_refill(uint32_t batch[RANDOM_BATCH]) {
    for (int i = RANDOM_BATCH - 1; i >= 0; --i) {
        int other = (i + 24) % RANDOM_BATCH;
        batch[i] = (batch[i] + RANDOM_MODULUS - batch[other]) % RANDOM_MODULUS;
    }
}

static void random_start(TexState *s, long seed) {
    int64_t magnitude = seed;
    if (magnitude < 0) {
        magnitude = -magnitude;
    }
    while (magnitude >= RANDOM_MODULUS) {
        magnitude /= 2;
    }
    uint32_t series[RANDOM_BATCH + 1];
    series[0] = (uint32_t)magnitude;
    series[1] = 1;
    for (int i = 2; i <= RANDOM_BATCH; ++i) {
        series[i] = (series[i - 2] + RANDOM_MODULUS - series[i - 1]) % RANDOM_MODULUS;
    }
    uint32_t batch[RANDOM_BATCH];
    for (int i = 0; i < RANDOM_BATCH; ++i) {
        batch[RANDOM_BATCH - 1 - (21 * i) % RANDOM_BATCH] = series[i + 1];
    }
    for (int pass = 0; pass < 3; ++pass) {
        random_refill(batch);
    }
    for (int i = 0; i < RANDOM_BATCH; ++i) {
        cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + i), batch[i], true);
    }
    /* The first batch omits its first entry; later batches use every entry. */
    cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + RANDOM_BATCH), 1, true);
    cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_READY), 1, true);
}

long pdf_unif_rand(TexState *s, long x) {
    if (!cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_READY))) {
        random_start(s, (long)cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_SEED)));
    }
    long position = (long)cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + RANDOM_BATCH));
    if (position < 0 || position > RANDOM_BATCH) {
        tex_fatal(s, "Invalid random batch position");
    }
    if (position == RANDOM_BATCH) {
        uint32_t batch[RANDOM_BATCH];
        for (int i = 0; i < RANDOM_BATCH; ++i) {
            batch[i] = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + i));
        }
        random_refill(batch);
        for (int i = 0; i < RANDOM_BATCH; ++i) {
            cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + i), batch[i], true);
        }
        position = 0;
    }
    int64_t raw = (long)cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + position));
    cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_STATE + RANDOM_BATCH), position + 1, true);
    int64_t bound = x;
    if (bound < 0) {
        bound = -bound;
    }
    long result = (long)((bound * raw + RANDOM_MODULUS / 2) / RANDOM_MODULUS);
    if (result == bound) {
        result = 0;
    }
    if (x < 0) {
        result = -result;
    }
    return result;
}

void pdf_extension(TexState *s, long code) {
    switch (code) {
    case 15: pdf_colorstack_scan(s); return;
    case 16: pdf_obj_command(s, false); return;
    case 17: pdf_refobj_command(s); return;
    case 18: pdf_xform_command(s, false); return;
    case 19: pdf_refxform_command(s); return;
    case 20: pdf_ximage_command(s, false); return;
    case 21: pdf_refximage_command(s); return;
    case 22: pdf_annot_command(s); return;
    case 23: pdf_startlink_command(s); return;
    case 24: pdf_endlink_command(s); return;
    case 25: pdf_outline_command(s); return;
    case 26: pdf_dest_command(s); return;
    case 30: pdf_savepos_command(s); return;
    case 31: pdf_text_item_command(s, PI_NAMES); return;
    case 32: pdf_text_item_command(s, PI_TRAILER); return;
    case 33: pdf_map_command(s, true); return;
    case 34: pdf_map_command(s, false); return;
    case 38: pdf_runninglink_command(s, false); return;
    case 39: pdf_runninglink_command(s, true); return;
    case 40: pdf_font_expand(s); return;
    case 41: pdf_no_ligatures(s); return;
    case 42: pdf_font_attr_command(s, false); return;
    case 43: pdf_font_attr_command(s, true); return;
    default: break;
    }
    if (code == 13) {            /* \pdfsetrandomseed */
        long seed = scan_int(s);
        if (seed < 0) {
            seed = -seed;
        }
        cell_set(s, CELL(REGION_PSEUDO, PS_RANDOM_SEED), seed, true);
        random_start(s, seed);
        return;
    }
    if (code == 14) {            /* \pdfresettimer */
        cell_set(s, CELL(REGION_PSEUDO, PS_CLOCK_BASE), (long)cell_get(s, CELL(REGION_PSEUDO, PS_CLOCK_TICKS)), true);
        return;
    }
    static const char *const names[] = {"", "", "", "", "", "", "\\pdfliteral", "\\pdfsave", "\\pdfrestore", "\\pdfsetmatrix", "\\pdfinfo", "\\pdfcatalog"};
    bool dvi = (long)cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0;
    if (code == 12) {
        pdf_glyph_to_unicode_command(s);
        return;
    }
    if (code == 10 || code == 11) {
        if (code == 11) { pdf_catalog_command(s); return; }
        TokList *l = scan_toks(s, false, true);
        if (dvi) {
            pdf_warn_text_only(s, names[code], "not allowed in DVI mode (\\pdfoutput <= 0); ignoring it");
            toklist_release(l);
            return;
        }
        StrBuf *text = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = text;
        token_show(s, l);
        s->capture = saved;
        toklist_release(l);
        PdfItem *item = pdf_item_new(code == 10 ? PI_INFO : PI_CATALOG);
        pdf_item_text(item, text->data, text->length);
        sb_free(s, text);
        pdf_ship(s, item);
        return;
    }
    if (dvi) pdf_fatal_error(s, names[code], "not allowed in DVI mode (\\pdfoutput <= 0)");
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = code == 6 ? WS_PDF_LITERAL : code == 7 ? WS_PDF_SAVE : code == 8 ? WS_PDF_RESTORE : WS_PDF_SETMATRIX;
    if (code == 6) {
        NameId k = s->cur_cs;
        bool ship = scan_keyword(s, "shipout");
        s->cur_cs = k;
        w->b = ship;
        w->a = scan_keyword(s, "direct") ? 2 : scan_keyword(s, "page") ? 1 : 0;
        w->toks = scan_toks(s, false, !ship);
    } else if (code == 9) w->toks = scan_toks(s, false, true);
    tail_append(s, w);
}
