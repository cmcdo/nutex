/* Fonts: TFM decoding (TeX's read_font_info, with all of its consistency checks), the \font
 * command, character nodes and the font-dependent helpers. */
#include "tex.h"
#include "font.h"
#include "mfont.h"
#include "otfont.h"
#include "native.h"

#include <stdlib.h>
#include <string.h>

/* ---- the table of loaded fonts ---- */

static void font_free(Font *f) {
    if (!f) return;
    free(f->name); free(f->area); free(f->expmap); free(f->vf_locals); free(f->param); free(f->info); free(f->lk); free(f->kerns); free(f->ext);
    for (int i = 0; i < 256; ++i) node_release(f->glyph[i]);
    otfont_free(f->ot);
    free(f);
}

/* pdfTeX's expansion and protrusion: the font entries it makes (roadmap 5.19). */
static int32_t scale_round(int32_t w, long num, long den) {       /* round(w * num / den), halves away from zero */
    int64_t v = (int64_t)w * num;
    int64_t r = v >= 0 ? (v + den / 2) / den : -((-v + den / 2) / den);
    return (int32_t)r;
}

static long expanded_entry(TexState *s, long f, int ratio);

static long fonts_append(TexState *s, Font *x) {
    if (s->nfonts == s->fonts_cap) {
        s->fonts_cap *= 2;
        s->fonts = xrealloc(s->fonts, s->fonts_cap * sizeof *s->fonts);
    }
    s->fonts[s->nfonts] = x;
    return (long)s->nfonts++;
}

/* The font f expanded by `ratio` thousandths (the font itself for 0): a hidden entry of the identity table with the widths of
 * f scaled and nothing else (an expanded font is only ever measured and written). */
long font_expanded(TexState *s, long f, int ratio) {
    if (s->fonts[f]->base1) f = s->fonts[f]->base1 - 1;
    if (ratio == 0 || f == 0) return f;
    if (ratio + EXP_OFFSET < 0 || ratio + EXP_OFFSET >= EXP_RANGE) tex_fatal(s, "This can't happen (expansion ratio)");
    Font *b = s->fonts[f];
    if (!b->expmap) {
        b->expmap = xcalloc(EXP_RANGE, sizeof *b->expmap);
        for (size_t i = 1; i < s->nfonts; ++i)
            if (s->fonts[i]->base1 == f + 1 && s->fonts[i]->vf1 == 0) b->expmap[s->fonts[i]->ratio + EXP_OFFSET] = (int32_t)i + 1;
    }
    int32_t *slot = &b->expmap[ratio + EXP_OFFSET];
    if (*slot) return *slot - 1;
    long id = expanded_entry(s, f, ratio);
    *slot = (int32_t)id + 1;
    return id;
}

/* An expanded virtual font's instance of the font of one of its definitions (see Font.vf1): one per expanded virtual font and
 * definition, whatever other font has the same file and size. */
long font_vf_expanded(TexState *s, long vf, long local, long nlocals, long real) {
    Font *v = s->fonts[vf];
    if (v->base1 == 0 || v->ratio == 0) {
        tex_fatal(s, "This can't happen (an instance for a virtual font that is not expanded)");
    }
    if (local < 0 || local >= nlocals || nlocals > INT32_MAX) {
        tex_fatal(s, "This can't happen (a font definition of a virtual font)");
    }
    if (s->fonts[real]->base1 != 0) {
        real = s->fonts[real]->base1 - 1;
    }
    if (v->vf_locals == NULL || v->vf_nlocals < nlocals) {
        int32_t *made = xcalloc((size_t)nlocals, sizeof *made);
        for (size_t i = 1; i < s->nfonts; ++i) {
            const Font *e = s->fonts[i];
            if (e->vf1 == vf + 1 && e->vf_local < nlocals) {
                made[e->vf_local] = (int32_t)i + 1;
            }
        }
        free(v->vf_locals);
        v->vf_locals = made;
        v->vf_nlocals = (int32_t)nlocals;
    }
    int32_t at = v->vf_locals[local];
    if (at != 0) {
        if (s->fonts[at - 1]->base1 != real + 1) {
            tex_fatal(s, "This can't happen (a font definition of a virtual font changed)");
        }
        return at - 1;
    }
    long id = expanded_entry(s, real, v->ratio);
    s->fonts[id]->vf1 = (int32_t)vf + 1;
    s->fonts[id]->vf_local = (int32_t)local;
    v = s->fonts[vf];
    v->vf_locals[local] = (int32_t)id + 1;
    return id;
}

/* A new entry of the identity table: font f (not itself an instance) expanded by `ratio`. */
static long expanded_entry(TexState *s, long f, int ratio) {
    Font *b = s->fonts[f];
    Font *x = xcalloc(1, sizeof *x);
    x->name = xstrdup(b->name);
    x->area = xstrdup(b->area);
    x->size = b->size; x->dsize = b->dsize; x->blob = b->blob;
    x->bc = b->bc; x->ec = b->ec;
    x->np = 7;
    x->param = xcalloc(7, sizeof *x->param);
    int nchars = x->ec >= x->bc ? x->ec - x->bc + 1 : 0;
    x->info = xcalloc((size_t)nchars + 1, sizeof *x->info);
    for (int i = 0; i < nchars; ++i) {
        x->info[i] = b->info[i];
        x->info[i].wd = scale_round(b->info[i].wd, 1000 + ratio, 1000);
    }
    x->bchar_label = -1; x->bchar = x->false_bchar = NON_CHAR;
    x->cs = NAME_NONE;
    x->base1 = (int32_t)f + 1;
    x->ratio = ratio;
    x->is_ls = b->is_ls; x->letterspace = b->letterspace; x->ls_extra = b->ls_extra;     /* an expanded letterspaced font is still letterspaced */
    return fonts_append(s, x);
}

/* pdfTeX keeps one expanded font per metric file, size and ratio, shared by every font of that file and size that is set up for
 * expansion; it takes the identifier of the font that last claimed it, and a font claims a ratio the first time it needs it
 * (its limits when \\pdffontexpand sets it up). So a font loaded again after the first was set up for expansion (new_font) can
 * give its name to the expanded instances the first one uses (roadmap 5.71). The core keeps an instance per font; the shared one
 * is the instance of the first entry of the identity table with the same file and size (font_group), and two cells of
 * REGION_FONTEXP beside \\pdffontexpand's say who claimed what: FX_CLAIMED on a font's own instance (1 once the font claimed the
 * ratio) and FX_OWNER on the shared instance (the font identifier text of the last font that claimed it, plus one). */
enum { FX_CLAIMED = 8, FX_OWNER = 9 };

static long font_group(const TexState *s, long f) {
    const Font *b = s->fonts[f];
    for (size_t i = 1; i < s->nfonts; ++i) {
        const Font *e = s->fonts[i];
        if (e->base1 != 0) {
            continue;
        }
        if (e->size == b->size && !strcmp(e->name, b->name) && !strcmp(e->area, b->area)) {
            return (long)i;
        }
    }
    return f;
}

void font_expansion_claim(TexState *s, long f, int ratio) {
    if (ratio == 0) {
        return;
    }
    long base = font_base(s, f);
    long own = font_expanded(s, base, ratio);
    region_grow(&s->regions[REGION_FONTEXP], ((size_t)own + 1) * 16);
    if (cell_get(s, FONTEXP_CELL(own, FX_CLAIMED)) != 0) {
        return;
    }
    cell_set(s, FONTEXP_CELL(own, FX_CLAIMED), 1, true);
    long shared = font_expanded(s, font_group(s, base), ratio);
    region_grow(&s->regions[REGION_FONTEXP], ((size_t)shared + 1) * 16);
    Value text = cell_get(s, FONTPAR_CELL(base, FP_IDTEXT));
    cell_set(s, FONTEXP_CELL(shared, FX_OWNER), text + 1, true);
}

/* The font identifier text an expanded instance prints with: that of the last font that claimed its shared instance. */
static long font_instance_text(TexState *s, long f) {
    long base = font_base(s, f);
    long fallback = (long)cell_get(s, FONTPAR_CELL(base, FP_IDTEXT));
    long group = font_group(s, base);
    Font *g = s->fonts[group];
    long ratio = s->fonts[f]->ratio;
    if (ratio + EXP_OFFSET < 0 || ratio + EXP_OFFSET >= EXP_RANGE) {
        tex_fatal(s, "This can't happen (expansion ratio)");
    }
    long shared = -1;
    if (g->expmap != NULL) {
        if (g->expmap[ratio + EXP_OFFSET] != 0) {
            shared = g->expmap[ratio + EXP_OFFSET] - 1;
        }
    } else {
        for (size_t i = 1; i < s->nfonts; ++i) {
            if (s->fonts[i]->base1 == group + 1 && s->fonts[i]->ratio == ratio && s->fonts[i]->vf1 == 0) {
                shared = (long)i;
            }
        }
    }
    if (shared < 0) {
        /* no font claimed the ratio (an instance made only for the packets of a virtual font, which never prints) */
        return fallback;
    }
    Value owner = cell_get(s, FONTEXP_CELL(shared, FX_OWNER));
    if (owner == 0) {
        return fallback;
    }
    return (long)owner - 1;
}

/* The font a copy or a letterspaced font was made from, or an expanded font's base: the one the PDF writer knows. */
long font_root(const TexState *s, long f) {
    for (;;) {
        const Font *x = s->fonts[f];
        if (x->base1) f = x->base1 - 1;
        else if (x->src1) f = x->src1 - 1;
        else return f;
    }
}

void fonts_init(TexState *s) {
    Font *f = xcalloc(1, sizeof *f);
    f->name = xstrdup("nullfont");
    f->area = xstrdup("");
    f->bc = 1; f->ec = 0;
    f->np = 7;
    f->param = xcalloc(7, sizeof *f->param);
    f->bchar_label = -1;
    f->bchar = f->false_bchar = NON_CHAR;
    f->cs = NAME_NONE;
    s->fonts = xmalloc(16 * sizeof *s->fonts);
    s->fonts_cap = 16;
    s->fonts[0] = f;
    s->nfonts = 1;
    s->fid_text = xmalloc(8 * sizeof *s->fid_text);
    s->fid_cap = 8;
    s->fid_text[0] = xstrdup("nullfont");
    s->nfid = 1;
}

void fonts_free(TexState *s) {
    for (size_t i = 0; i < s->nfonts; ++i) font_free(s->fonts[i]);
    free(s->fonts);
    for (size_t i = 0; i < s->nfid; ++i) free(s->fid_text[i]);
    free(s->fid_text);
    free(s->fcs);
}

static long fid_text_intern(TexState *s, const char *text) {
    for (size_t i = 0; i < s->nfid; ++i)
        if (!strcmp(s->fid_text[i], text)) return (long)i;
    if (s->nfid == s->fid_cap) {
        s->fid_cap *= 2;
        s->fid_text = xrealloc(s->fid_text, s->fid_cap * sizeof *s->fid_text);
    }
    s->fid_text[s->nfid] = xstrdup(text);
    return (long)s->nfid++;
}

/* print_esc(font_id_text(f)): the control sequence \font gave the font. */
void print_font_id(TexState *s, long f) {
    long ratio = s->fonts[f]->ratio;
    long t = 0;
    if (s->fonts[f]->base1) {
        t = font_instance_text(s, f);       /* an expanded font prints as the font that claimed it followed by the ratio */
    } else {
        t = (long)cell_get(s, FONTPAR_CELL(f, FP_IDTEXT));
    }
    print_esc(s, (const uint8_t *)s->fid_text[t], strlen(s->fid_text[t]));
    if (ratio != 0) {
        print_str(s, " (");
        if (ratio > 0) print_char(s, '+');
        print_int(s, ratio);
        print_char(s, ')');
    }
}

/* The name TeX prints for \fontname and for `select font`. XeTeX puts the name of a native font in quotes: double ones, or single
 * ones when the name has a double quote. */
void print_font_name(TexState *s, long f) {
    const Font *font = font_of(s, f);
    if (font->ot != NULL) {
        char quote = '"';
        if (strchr(font->name, '"') != NULL) {
            quote = '\'';
        }
        print_char(s, quote);
        print_text_codes(s, (const uint8_t *)(font->name), strlen(font->name));
        print_char(s, quote);
    } else {
        print_text_codes(s, (const uint8_t *)(font->name), strlen(font->name));
    }
    if (font->size != font->dsize) {
        print_str(s, " at ");
        print_scaled(s, font->size);
        print_str(s, "pt");
    }
}

/* ---- TFM decoding ---- */

typedef struct { const uint8_t *d; size_t n, pos; bool bad; } TfmReader;

static int rd_byte(TfmReader *r) {
    if (r->pos >= r->n) { r->bad = true; return 0; }
    return r->d[r->pos++];
}

static int rd_sixteen(TfmReader *r) {
    int a = rd_byte(r);
    if (a > 127) r->bad = true;
    return a * 256 + rd_byte(r);
}

/* store_scaled: a fix_word scaled by z (TeX's alpha/beta algorithm). Returns false when malformed. */
static bool rd_scaled(TfmReader *r, long z, long alpha, long beta, int32_t *out) {
    long a = rd_byte(r), b = rd_byte(r), c = rd_byte(r), d = rd_byte(r);
    long sw = (((((d * z) / 0400) + (c * z)) / 0400) + (b * z)) / beta;
    if (a == 0) *out = (int32_t)sw;
    else if (a == 255) *out = (int32_t)(sw - alpha);
    else return false;
    return true;
}

/* Decodes a TFM file for size request `s` (TeX's convention: > 0 an at-size, -1000 the design size,
 * other negatives a magnification). Returns NULL when the file is malformed. */
static Font *tfm_decode(TexState *state, const uint8_t *data, size_t length, long request) {
    TfmReader rd = {data, length, 0, false};
    int lf = rd_sixteen(&rd), lh = rd_sixteen(&rd), bc = rd_sixteen(&rd), ec = rd_sixteen(&rd);
    if (rd.bad) return NULL;
    if (bc > ec + 1 || ec > 255) return NULL;
    if (bc > 255) { bc = 1; ec = 0; }
    int nw = rd_sixteen(&rd), nh = rd_sixteen(&rd), nd = rd_sixteen(&rd), ni = rd_sixteen(&rd);
    int nl = rd_sixteen(&rd), nk = rd_sixteen(&rd), ne = rd_sixteen(&rd), np = rd_sixteen(&rd);
    if (rd.bad) return NULL;
    if (lf != 6 + lh + (ec - bc + 1) + nw + nh + nd + ni + nl + nk + ne + np) return NULL;
    if (nw == 0 || nh == 0 || nd == 0 || ni == 0) return NULL;
    if (length < (size_t)lf * 4) return NULL;
    if (lh < 2) return NULL;
    rd.pos += 4;                                        /* the check sum */
    long z = rd_sixteen(&rd);
    z = z * 0400 + rd_byte(&rd);
    z = (z * 020) + (rd_byte(&rd) / 020);
    if (rd.bad || z < UNITY) return NULL;
    rd.pos += 4 * (size_t)(lh - 2);
    Font *f = xcalloc(1, sizeof *f);
    f->bc = bc; f->ec = ec;
    f->dsize = (int32_t)z;
    if (request != -1000) z = request >= 0 ? request : xn_over_d(z, -request, 1000, &state->remainder);
    f->size = (int32_t)z;
    f->cs = NAME_NONE;
    int nchars = ec - bc + 1;
    if (nchars < 0) nchars = 0;
    f->info = xcalloc((size_t)nchars + 1, sizeof *f->info);
    /* the character info table: width, height, depth, italic indices, tag and remainder */
    uint8_t *raw = xmalloc(((size_t)nchars + 1) * 4);
    for (int i = 0; i < nchars; ++i) {
        int a = rd_byte(&rd), b = rd_byte(&rd), c = rd_byte(&rd), d = rd_byte(&rd);
        raw[4 * i] = (uint8_t)a; raw[4 * i + 1] = (uint8_t)b; raw[4 * i + 2] = (uint8_t)c; raw[4 * i + 3] = (uint8_t)d;
        if (a >= nw || b / 020 >= nh || b % 020 >= nd || c / 4 >= ni) goto bad;
        switch (c % 4) {
        case LIG_TAG: if (d >= nl) goto bad; break;
        case EXT_TAG: if (d >= ne) goto bad; break;
        case LIST_TAG: {
            if (d < bc || d > ec) goto bad;
            int cur = bc + i;
            while (d < cur) {
                int ct = raw[4 * (d - bc) + 2] % 4;
                if (ct != LIST_TAG) break;
                d = raw[4 * (d - bc) + 3];
            }
            if (d == cur) goto bad;
            break;
        }
        default: break;
        }
        f->info[i].tag = (uint8_t)(c % 4);
        f->info[i].rem = (uint8_t)raw[4 * i + 3];
        f->info[i].exists = a > 0;
    }
    /* scaled tables */
    long alpha = 16;
    while (z >= 040000000L) { z /= 2; alpha += alpha; }
    long beta = 256 / alpha;
    alpha *= z;
    int32_t *wd = xcalloc((size_t)nw, sizeof *wd), *ht = xcalloc((size_t)nh, sizeof *ht);
    int32_t *dp = xcalloc((size_t)nd, sizeof *dp), *ic = xcalloc((size_t)ni, sizeof *ic);
    bool ok = true;
    for (int i = 0; i < nw && ok; ++i) ok = rd_scaled(&rd, z, alpha, beta, &wd[i]);
    for (int i = 0; i < nh && ok; ++i) ok = rd_scaled(&rd, z, alpha, beta, &ht[i]);
    for (int i = 0; i < nd && ok; ++i) ok = rd_scaled(&rd, z, alpha, beta, &dp[i]);
    for (int i = 0; i < ni && ok; ++i) ok = rd_scaled(&rd, z, alpha, beta, &ic[i]);
    if (ok && (wd[0] != 0 || ht[0] != 0 || dp[0] != 0 || ic[0] != 0)) ok = false;
    if (ok) {
        for (int i = 0; i < nchars; ++i) {
            f->info[i].wd = wd[raw[4 * i]];
            f->info[i].ht = ht[raw[4 * i + 1] / 020];
            f->info[i].dp = dp[raw[4 * i + 1] % 020];
            f->info[i].ic = ic[raw[4 * i + 2] / 4];
        }
    }
    free(wd); free(ht); free(dp); free(ic);
    if (!ok || rd.bad) goto bad;
    /* ligature/kern program */
    int bch_label = 077777, bchar = 256;
    f->nl = nl;
    f->lk = xcalloc((size_t)nl + 1, sizeof *f->lk);
    {
        int a = 0, c = 0, d = 0;
        for (int k = 0; k < nl; ++k) {
            a = rd_byte(&rd); int b = rd_byte(&rd); c = rd_byte(&rd); d = rd_byte(&rd);
            f->lk[k].skip = (uint8_t)a; f->lk[k].next = (uint8_t)b; f->lk[k].op = (uint8_t)c; f->lk[k].rem = (uint8_t)d;
            if (a > 128) {
                if (256 * c + d >= nl) goto bad;
                if (a == 255 && k == 0) bchar = b;
            } else {
                if (b != bchar) { if (b < bc || b > ec || !f->info[b - bc].exists) goto bad; }
                if (c < 128) { if (d < bc || d > ec || !f->info[d - bc].exists) goto bad; }
                else if (256 * (c - 128) + d >= nk) goto bad;
                if (a < 128 && k + a + 1 >= nl) goto bad;
            }
        }
        if (nl > 0 && a == 255) bch_label = 256 * c + d;
    }
    f->nk = nk;
    f->kerns = xcalloc((size_t)nk + 1, sizeof *f->kerns);
    {
        long z2 = z;
        for (int k = 0; k < nk; ++k)
            if (!rd_scaled(&rd, z2, alpha, beta, &f->kerns[k])) goto bad;
    }
    f->ne = ne;
    f->ext = xcalloc((size_t)ne + 1, sizeof *f->ext);
    for (int k = 0; k < ne; ++k) {
        int a = rd_byte(&rd), b = rd_byte(&rd), c = rd_byte(&rd), d = rd_byte(&rd);
        f->ext[k].top = (uint8_t)a; f->ext[k].mid = (uint8_t)b; f->ext[k].bot = (uint8_t)c; f->ext[k].rep = (uint8_t)d;
        if (a != 0 && (a < bc || a > ec || !f->info[a - bc].exists)) goto bad;
        if (b != 0 && (b < bc || b > ec || !f->info[b - bc].exists)) goto bad;
        if (c != 0 && (c < bc || c > ec || !f->info[c - bc].exists)) goto bad;
        if (d < bc || d > ec || !f->info[d - bc].exists) goto bad;
    }
    /* parameters */
    f->np = np >= 7 ? np : 7;
    f->param = xcalloc((size_t)f->np, sizeof *f->param);
    for (int k = 1; k <= np; ++k) {
        if (k == 1) {
            int sw = rd_byte(&rd);
            if (sw > 127) sw -= 256;
            sw = sw * 0400 + rd_byte(&rd);
            sw = sw * 0400 + rd_byte(&rd);
            f->param[0] = (int32_t)((sw * 020) + (rd_byte(&rd) / 020));
        } else if (!rd_scaled(&rd, z, alpha, beta, &f->param[k - 1])) goto bad;
    }
    if (rd.bad) goto bad;
    f->bchar_label = bch_label < nl ? bch_label : -1;
    f->bchar = bchar;
    f->false_bchar = bchar;
    if (bchar <= ec && bchar >= bc && f->info[bchar - bc].exists) f->false_bchar = NON_CHAR;
    free(raw);
    return f;
bad:
    free(raw);
    font_free(f);
    return NULL;
}

/* ---- finding the file ---- */

/* The bytes of a TFM file; *where (when not NULL) gets the path it was read from, malloc'd. */
static bool tfm_bytes(TexState *s, const char *area, const char *name, uint8_t **data, size_t *length, char **where) {
    size_t n = strlen(area) + strlen(name) + 5;
    char *path = xmalloc(n);
    snprintf(path, n, "%s%s.tfm", area, name);
    bool ok = read_file_any(s, path, data, length);          /* working directory first, as kpathsea does */
    if (ok && where != NULL) {
        *where = xstrdup(path);
    }
    if (!ok && !*area) {
        char *found = NULL;
        char why[1024];
        if (tree_get(&s->tfm_tree, "fonts/tfm", path, &found, why, sizeof why) == TREE_FAILED) {
            free(path);                                       /* (before the jump that ends the job) */
            tex_fetch_failed(s, why);
        }
        if (found) {
            ok = file_read_all(found, data, length);
            if (ok) {
                manifest_note(s, found, *data, *length, false);
                if (where != NULL) {
                    *where = xstrdup(found);
                }
            }
            free(found);
        }
        if (!found) {
            /* kpathsea runs mktextfm: a font with a METAFONT source is made (mfont.h) */
            MfontStatus made = mfont_tfm(s, name, data, length);
            switch (made) {
            case MFONT_MADE:
                ok = true;
                break;
            case MFONT_NO_SOURCE:
                break;
            case MFONT_FAILED:
                break;
            }
        }
    }
    free(path);
    return ok;
}

/* ---- the \font command ---- */

/* Whether two fonts are both TFM fonts, or native fonts of the same face and mapping (the rest of a native font's identity is its
 * name, which holds the specification, its file and its size). */
static bool native_same(const Font *a, const Font *b) {
    if (a->ot == NULL && b->ot == NULL) {
        return true;
    }
    if (a->ot == NULL || b->ot == NULL) {
        return false;
    }
    if (otfont_index(a->ot) != otfont_index(b->ot)) {
        return false;
    }
    return otfont_mapping_blob(a->ot) == otfont_mapping_blob(b->ot);
}

/* The entry of the identity table for a file loaded at a size: an expanded instance and a copy are never it. `key` is 0 for the
 * file's own entry, and for a second font from the same file in one timeline (pdfTeX loads the file again when the font that has
 * it is set up for expansion, see new_font) the place in the timeline where it was loaded, so that a replay finds the same entry. */
static Font *font_intern(TexState *s, Font *parsed, const char *name, const char *area, uint32_t blob, long key, long *id) {
    for (size_t i = 1; i < s->nfonts; ++i) {
        const Font *e = s->fonts[i];
        if (e->base1 != 0 || e->src1 != 0 || e->copy_key != key) {
            continue;
        }
        if (!native_same(e, parsed)) {
            continue;
        }
        if (e->blob == blob && e->size == parsed->size && !strcmp(e->name, name) && !strcmp(e->area, area)) {
            font_free(parsed);
            *id = (long)i;
            return s->fonts[i];
        }
    }
    if (parsed->ot != NULL) {
        /* a native font's space is shaped only for a font new to the table: an entry found is the same font file, specification
         * and size, and has the same space */
        otfont_set_space(s, parsed);
    }
    if (s->nfonts == s->fonts_cap) {
        s->fonts_cap *= 2;
        s->fonts = xrealloc(s->fonts, s->fonts_cap * sizeof *s->fonts);
    }
    parsed->name = xstrdup(name);
    parsed->area = xstrdup(area);
    parsed->blob = blob;
    parsed->copy_key = (int32_t)key;
    s->fonts[s->nfonts] = parsed;
    *id = (long)s->nfonts++;
    return parsed;
}

/* Registers font `id` as loaded in this timeline and sets its parameter cells. */
static void font_register(TexState *s, long id) {
    const Font *f = font_of(s, id);
    /* the code tables of the font exist from now on (a cell that is read before it was ever written is a slow read: state.h) */
    region_grow(&s->regions[REGION_FONTCODE], ((size_t)id + 1) * 2048);
    region_grow(&s->regions[REGION_FONTEF], ((size_t)id + 1) * 256);
    region_grow(&s->regions[REGION_FONTEXP], ((size_t)id + 1) * 16);
    long ptr = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONT_PTR));
    cell_set(s, CELL(REGION_PSEUDO, PS_FONT_PTR), ptr + 1, true);
    cell_set(s, CELL(REGION_FONTSEL, FONTSEL_ORDER + ptr + 1), id, true);
    cell_set(s, FONTPAR_CELL(id, FP_COUNT), f->np, true);
    for (int n = 1; n <= f->np; ++n) cell_set(s, FONTPAR_CELL(id, n), f->param[n - 1], true);
    cell_set(s, FONTPAR_CELL(id, FP_HYPHEN), cell_get(s, CELL(REGION_INT, INT_DEFAULTHYPHENCHAR)), true);
    cell_set(s, FONTPAR_CELL(id, FP_SKEW), cell_get(s, CELL(REGION_INT, INT_DEFAULTSKEWCHAR)), true);
}

static void split_area(const StrBuf *full, char **area, char **name) {
    size_t n = full->length, slash = 0;
    bool any = false;
    for (size_t i = 0; i < n; ++i) if (full->data[i] == '/') { slash = i + 1; any = true; }
    size_t dot = n;
    for (size_t i = slash; i < n; ++i) if (full->data[i] == '.') dot = i;
    (void)any;
    *area = xmalloc(slash + 1);
    if (slash) memcpy(*area, full->data, slash);
    (*area)[slash] = 0;
    *name = xmalloc(dot - slash + 1);
    if (dot > slash) memcpy(*name, full->data + slash, dot - slash);
    (*name)[dot - slash] = 0;
}

/* The identifier text TeX keeps for the control sequence u that names a font (font_id_text): its name, FONT plus the character
 * for an active character, FONT for \\csname\\endcsname. */
static long fid_text_of_cs(TexState *s, NameId u) {
    char text[8];
    long active = name_active_char(&s->names, u);
    if (active >= 256) {
        uint8_t code[4];
        int n = utf8_encode((uint32_t)active, code);
        memcpy(text, "FONT", 4);
        memcpy(text + 4, code, (size_t)n);
        text[4 + n] = 0;
        return fid_text_intern(s, text);
    }
    if (u >= NAME_FIRST_MULTI) {
        size_t length;
        const uint8_t *nm = name_text(&s->names, u, &length);
        char *copy = xmalloc(length + 1);
        memcpy(copy, nm, length);
        copy[length] = 0;
        long fid = fid_text_intern(s, copy);
        free(copy);
        return fid;
    }
    if (u >= NAME_SINGLE_BASE && u < NAME_NULL) {
        size_t length;
        const uint8_t *nm = name_text(&s->names, u, &length);
        memcpy(text, nm, length);
        text[length] = 0;
        return fid_text_intern(s, text);
    }
    if (u == NAME_NULL) return fid_text_intern(s, "FONT");
    text[0] = 'F'; text[1] = 'O'; text[2] = 'N'; text[3] = 'T'; text[4] = (char)(u - NAME_ACTIVE_BASE); text[5] = 0;
    return fid_text_intern(s, text);
}

/* XeTeX's load_native_font: the native font of `spec` at `size`, -1 when there is none. A font of the same name (XeTeX's full name)
 * and size that this timeline has loaded is that font. */
static long native_font(TexState *s, const char *spec, long size, long ptr) {
    Font *parsed = NULL;
    char *full_name = NULL;
    OtLoadResult result = otfont_load(s, spec, size, &parsed, &full_name);
    switch (result) {
    case OT_LOAD_NOT_FOUND:
        return -1;
    case OT_LOAD_OK:
        break;
    }
    for (long k = 1; k <= ptr; ++k) {
        long id = (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_ORDER + k));
        const Font *e = font_of(s, id);
        if (e->ot != NULL && strcmp(e->name, full_name) == 0 && e->size == parsed->size) {
            font_free(parsed);
            free(full_name);
            return id;
        }
    }
    if (ptr >= MAX_FONTS - 1) {
        font_free(parsed);
        free(full_name);
        return -1;
    }
    long f = -1;
    font_intern(s, parsed, full_name, "", otfont_blob(parsed->ot), 0, &f);
    free(full_name);
    font_register(s, f);
    return f;
}

void new_font(TexState *s, bool global) {
    get_r_token(s);
    NameId u = s->cur_cs;
    long t_fid = fid_text_of_cs(s, u);
    const char *t = s->fid_text[t_fid];
    cell_assign(s, CELL(REGION_MEANING, u), MEANING_MAKE(CMD_SET_FONT, 0), global);
    scan_optional_equals(s);
    StrBuf *full = sb_new(s);
    bool quoted = false;
    bool open_quote = false;
    scan_file_name_quoted(s, full, &quoted, &open_quote);
    char *spec = xmalloc(full->length + 1);
    memcpy(spec, full->data, full->length);
    spec[full->length] = 0;
    char *area, *name;
    split_area(full, &area, &name);
    sb_free(s, full);
    s->name_in_progress = true;
    long size;
    if (scan_keyword(s, "at")) {
        scan_normal_dimen(s);
        size = s->cur_val;
        if (size <= 0 || size >= 01000000000L) {
            print_err(s, "Improper `at' size (");
            print_scaled(s, size);
            print_str(s, "pt), replaced by 10pt");
            error_end(s);
            size = 10 * UNITY;
        }
    } else if (scan_keyword(s, "scaled")) {
        scan_int(s);
        size = -s->cur_val;
        if (s->cur_val <= 0 || s->cur_val > 32768) {
            print_err(s, "Illegal magnification has been changed to 1000");
            print_str(s, " (");
            print_int(s, s->cur_val);
            print_char(s, ')');
            error_end(s);
            size = -1000;
        }
    } else size = -1000;
    s->name_in_progress = false;

    long f = -1;
    /* if this font has already been loaded, use it; pdfTeX does not share a font that \pdffontexpand has set up: the same file
     * at the same size is then a new font, a second entry of the identity table (roadmap 5.71) */
    long ptr = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONT_PTR));
    bool shadowed = false;
    for (long k = 1; k <= ptr && f < 0; ++k) {
        long id = (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_ORDER + k));
        const Font *e = font_of(s, id);
        if (e->ot != NULL) {
            continue;
        }
        if (strcmp(e->name, name) || strcmp(e->area, area)) continue;
        bool same_size = false;
        if (size > 0) {
            same_size = size == e->size;
        } else {
            same_size = e->size == xn_over_d(e->dsize, -size, 1000, &s->remainder);
        }
        if (!same_size) {
            continue;
        }
        if (cell_get(s, FONTEXP_CELL(id, FX_STEP)) != 0) {
            shadowed = true;
            continue;
        }
        f = id;
    }
    long intern_key = 0;
    if (shadowed) {
        intern_key = ptr + 1;
    }
    /* XeTeX (read_font_info): a quoted name is an OpenType or TrueType font first, and a TFM file only when there is no such font;
     * an unquoted name is a TFM file first */
    bool tracing = s->unicode && cell_get(s, CELL(REGION_INT, INT_XETEXTRACINGFONTS)) > 0;
    if (f < 0 && tracing) {
        bool old = begin_diagnostic(s);
        print_nl(s, "Requested font \"");
        print_text_codes(s, (const uint8_t *)spec, strlen(spec));
        print_char(s, '"');
        if (size < 0) {
            print_str(s, " scaled ");
            print_int(s, -size);
        } else {
            print_str(s, " at ");
            print_scaled(s, size);
            print_str(s, "pt");
        }
        end_diagnostic(s, false, old);
    }
    if (f < 0 && s->unicode && quoted) {
        f = native_font(s, spec, size, ptr);
    }
    if (f < 0) {
        uint8_t *data;
        size_t length;
        char *tfm_path = NULL;
        bool opened = tfm_bytes(s, area, name, &data, &length, &tfm_path);
        if (opened && tracing) {
            bool old = begin_diagnostic(s);
            print_nl(s, " -> ");
            print_text_codes(s, (const uint8_t *)tfm_path, strlen(tfm_path));
            end_diagnostic(s, false, old);
        }
        free(tfm_path);
        long native = -1;
        if (!opened && s->unicode && !quoted) {
            native = native_font(s, spec, size, ptr);
        }
        Font *parsed = opened ? tfm_decode(s, data, length, size) : NULL;
        if (parsed && ptr >= MAX_FONTS - 1) { font_free(parsed); parsed = NULL; }
        if (parsed) {
            uint32_t blob = blob_intern(s, data, length);
            font_intern(s, parsed, name, area, blob, intern_key, &f);
            font_register(s, f);
        } else if (native >= 0) {
            f = native;
        } else if (s->unicode && cell_get(s, CELL(REGION_INT, INT_SUPPRESSFONTNOTFOUNDERROR)) > 0) {
            /* XeTeX: \suppressfontnotfounderror makes the font \nullfont without a word */
            f = 0;
        } else {
            print_err(s, "Font ");
            print_cs_plain(s, u);
            print_char(s, '=');
            if (s->unicode) {
                /* XeTeX: the name with its extension, and in quotes when it ended inside them (file_name_quote_char) */
                if (open_quote) {
                    print_char(s, '"');
                }
                print_file_name(s, spec);
                if (open_quote) {
                    print_char(s, '"');
                }
            } else {
                char *both = xmalloc(strlen(area) + strlen(name) + 1);
                sprintf(both, "%s%s", area, name);
                print_file_name(s, both);
                free(both);
            }
            if (size >= 0) { print_str(s, " at "); print_scaled(s, size); print_str(s, "pt"); }
            else if (size != -1000) { print_str(s, " scaled "); print_int(s, -size); }
            if (opened) {
                print_str(s, " not loadable: Bad metric (TFM) file");
            } else if (s->unicode) {
                print_str(s, " not loadable: Metric (TFM) file or installed font not found");
            } else {
                print_str(s, " not loadable: Metric (TFM) file not found");
            }
            error_end(s);
            f = 0;
            if (tracing) {
                bool old = begin_diagnostic(s);
                print_nl(s, " -> font not found, using \"nullfont\"");
                end_diagnostic(s, false, old);
            }
        }
        if (opened) free(data);
    }
    free(area);
    free(name);
    free(spec);
    cell_assign(s, CELL(REGION_MEANING, u), MEANING_MAKE(CMD_SET_FONT, f), global);
    cell_set(s, FONTPAR_CELL(f, FP_IDTEXT), fid_text_intern(s, t), true);
}

/* TeX's font_id_base+f: the control sequence that stands for font f in `\\the\\font`. Its printed text
 * is the font's current identifier text (a cell, so every unit that prints it reads that cell), which
 * is how TeX shows `\\a` for a token made when the font was `\\a` and `\\b` after `\\font\\b=` loaded the
 * same font again. The name table is identity data: the hidden name is made once per font. */
void font_cs_register(TexState *s, NameId id, long f) {
    s->fcs = xrealloc(s->fcs, (s->nfcs + 1) * sizeof *s->fcs);
    s->fcs[s->nfcs].id = id;
    s->fcs[s->nfcs++].font = f;
}

long font_cs_font(const TexState *s, NameId id) {
    for (size_t i = 0; i < s->nfcs; ++i)
        if (s->fcs[i].id == id) return s->fcs[i].font;
    return -1;
}

NameId font_cs(TexState *s, long f) {
    Font *font = s->fonts[f];
    if (font->cs == NAME_NONE) {
        font->cs = name_add_hidden(&s->names, (const uint8_t *)"FONT", 4);
        font_cs_register(s, font->cs, f);
    }
    if (cell_get(s, CELL(REGION_MEANING, font->cs)) != MEANING_MAKE(CMD_SET_FONT, f))
        cell_set(s, CELL(REGION_MEANING, font->cs), MEANING_MAKE(CMD_SET_FONT, f), true);
    return font->cs;
}

/* ---- characters ---- */

/* The code of a missing character after the character, in a Unicode document: (U+0041) for a native font, as XeTeX writes it, ("41)
 * for a TFM font */
static void print_lost_code(TexState *s, const Font *font, int c) {
    if (font->ot == NULL) {
        print_str(s, " (");
        print_hex(s, c);
        print_char(s, ')');
        return;
    }
    char text[16];
    snprintf(text, sizeof text, " (U+%04X)", (unsigned)c);
    print_str(s, text);
}

void char_warning(TexState *s, long f, int c) {
    long lost = (long)cell_get(s, CELL(REGION_INT, INT_TRACINGLOSTCHARS));
    if (lost <= 0) return;
    const Font *font = font_of(s, f);
    if (lost > 2) {
        /* \tracinglostchars of 3 or more makes a missing character an error (TeX Live 2021 and later) */
        print_err(s, "Missing character: There is no ");
        print_code(s, c);
        print_lost_code(s, font, c);
        print_str(s, " in font ");
        print_text_codes(s, (const uint8_t *)(font->name), strlen(font->name));
        error_end(s);
        return;
    }
    bool saved = s->online_override;
    if (s->etex_mode && lost > 1) s->online_override = true;      /* the trace goes to the terminal as well */
    bool old = begin_diagnostic(s);
    print_nl(s, "Missing character: There is no ");
    print_code(s, c);
    if (s->unicode) {
        print_lost_code(s, font, c);        /* (XeTeX gives the code too) */
    }
    print_str(s, " in font ");
    print_text_codes(s, (const uint8_t *)(font->name), strlen(font->name));
    print_char(s, '!');
    end_diagnostic(s, false, old);
    s->online_override = saved;
}

/* The shared node for character c of font f (a new reference). */
Node *char_node(TexState *s, long f, int c) {
    Font *font = s->fonts[f];
    if (!font->glyph[c]) {
        Node *n = node_new(&s->nodes, N_CHAR);
        n->font = (uint16_t)f;
        n->chr = (uint16_t)c;
        font->glyph[c] = n;
    }
    return node_retain(font->glyph[c]);
}

Node *new_character(TexState *s, long f, int c) {
    const Font *font = font_of(s, f);
    if (font->ot != NULL) {
        return native_character(s, f, (uint32_t)c);
    }
    if (font_has_char(font, c)) return char_node(s, f, c);
    char_warning(s, f, c);
    return NULL;
}

/* A font loaded for a virtual font's packets: interned like any other, but not one the document's timeline has loaded (no cells).
 * The working directory and the files this run wrote come first, as for \\font, and that lookup is made on every call, so the piece
 * that calls reads the same cells whatever this process loaded before (the font table outlives builds). An interned font is
 * reused only when it was made from the same bytes: those of the file found there, or, when there is none, those of the TeX tree,
 * which does not change during a session (4.5). */
long font_load_hidden(TexState *s, const char *area, const char *name, long size) {
    size_t path_size = strlen(area) + strlen(name) + 5;
    char *path = xmalloc(path_size);
    snprintf(path, path_size, "%s%s.tfm", area, name);
    uint8_t *data = NULL;
    size_t length = 0;
    bool local = read_file_any(s, path, &data, &length);
    uint32_t local_blob = 0;
    if (local) {
        local_blob = blob_intern(s, data, length);
    }
    for (size_t i = 1; i < s->nfonts; ++i) {
        const Font *e = s->fonts[i];
        if (e->size != size || strcmp(e->name, name) || strcmp(e->area, area)) {
            continue;
        }
        if (e->base1 || e->src1 || e->copy_key) {
            continue;                   /* an expanded instance, a copy, a letterspaced font or a second load: not the file's font */
        }
        bool same_bytes = false;
        if (local) {
            same_bytes = e->blob == local_blob;
        } else {
            same_bytes = e->from_tree;
        }
        if (same_bytes) {
            free(path);
            free(data);
            return (long)i;
        }
    }
    if (!local) {
        if (*area) {
            free(path);
            return -1;
        }
        char *found = NULL;
        char why[1024];
        if (tree_get(&s->tfm_tree, "fonts/tfm", path, &found, why, sizeof why) == TREE_FAILED) {
            free(path);                                       /* (before the jump that ends the job) */
            tex_fetch_failed(s, why);
        }
        if (!found) {
            free(path);
            return -1;
        }
        bool read = file_read_all(found, &data, &length);
        if (read) {
            manifest_note(s, found, data, length, false);
        }
        free(found);
        if (!read) {
            free(path);
            return -1;
        }
    }
    free(path);
    Font *parsed = tfm_decode(s, data, length, size);
    if (!parsed) {
        free(data);
        return -1;
    }
    uint32_t blob = blob_intern(s, data, length);
    free(data);
    long id;
    Font *interned = font_intern(s, parsed, name, area, blob, 0, &id);
    if (!local) {
        interned->from_tree = true;     /* (an entry \\font made from the same bytes is the tree's file as well) */
    }
    return id;
}

/* ---- \pdfcopyfont and \letterspacefont ---- */

/* The move before and after a character of a letterspaced font, as pdfTeX's packet holds it: half the extra space,
 * round_xn_over_d(quad, e, 2000) of the font it was made from, written as a fix_word of that font's size (vf_replace_z) and read
 * back at the letterspaced font's size. An expanded instance moves as the font it was made from (do_vf_packet does not scale the
 * moves); 0 for a font that is not letterspaced. */
int32_t font_letterspace_move(const TexState *s, long font) {
    const Font *f = font_of(s, font_base(s, font));
    if (f->is_ls == 0 || f->src1 == 0) {
        return 0;
    }
    const Font *source = font_of(s, (long)f->src1 - 1);
    int32_t quad = 0;
    if (source->np > 5) {
        quad = source->param[5];
    }
    int32_t w = round_mul_div(quad, f->letterspace, 2000);
    int32_t z = source->size;
    int32_t alpha = 16;
    while (z >= 0x800000) {
        z = z / 2;
        alpha = alpha + alpha;
    }
    int32_t beta = 256 / alpha;
    alpha = alpha * z;
    uint8_t bytes[4];
    bytes[0] = 0;
    if (w < 0) {
        bytes[0] = 255;
        w = alpha + w;
    }
    int64_t r = (int64_t)w * beta;
    bytes[1] = (uint8_t)(r / z);
    r = r % z;
    bytes[2] = 0;
    bytes[3] = 0;
    if (r != 0) {
        r = r * 256;
        bytes[2] = (uint8_t)(r / z);
        r = r % z;
    }
    if (r != 0) {
        r = r * 256;
        bytes[3] = (uint8_t)(r / z);
    }
    return vf_fix_scaled(bytes, f->size);
}


static Font *font_dup(const Font *f) {
    Font *x = xcalloc(1, sizeof *x);
    *x = *f;
    x->name = xstrdup(f->name);
    x->area = xstrdup(f->area);
    x->expmap = NULL;
    x->vf1 = 0;
    x->vf_local = 0;
    x->vf_locals = NULL;
    x->vf_nlocals = 0;
    memset(x->glyph, 0, sizeof x->glyph);
    x->param = xcalloc((size_t)f->np + 1, sizeof *x->param);
    memcpy(x->param, f->param, (size_t)f->np * sizeof *x->param);
    int nchars = f->ec >= f->bc ? f->ec - f->bc + 1 : 0;
    x->info = xcalloc((size_t)nchars + 1, sizeof *x->info);
    memcpy(x->info, f->info, (size_t)nchars * sizeof *x->info);
    x->lk = xcalloc((size_t)f->nl + 1, sizeof *x->lk);
    if (f->nl) memcpy(x->lk, f->lk, (size_t)f->nl * sizeof *x->lk);
    x->kerns = xcalloc((size_t)f->nk + 1, sizeof *x->kerns);
    if (f->nk) memcpy(x->kerns, f->kerns, (size_t)f->nk * sizeof *x->kerns);
    x->ext = xcalloc((size_t)f->ne + 1, sizeof *x->ext);
    if (f->ne) memcpy(x->ext, f->ext, (size_t)f->ne * sizeof *x->ext);
    x->cs = NAME_NONE;
    return x;
}

/* A new font made from f: an entry of the identity table keyed by the font, the place in the timeline where it was made and
 * the letterspacing (so that a replay makes the same entry). \\letterspacefont reads the TFM file again in pdfTeX, so the new
 * font has the parameters of the file and every width increased by round(quad * letterspace / 1000). */
long font_copy(TexState *s, long f, long key, bool ls, int letterspace) {
    const Font *src = s->fonts[f];
    if (src->ot != NULL) {
        if (ls) {
            tex_unsupported(s, "\\letterspacefont of a native font (XeTeX has no \\letterspacefont)");
        }
        tex_unsupported(s, "\\pdfcopyfont of a native font (XeTeX has no \\pdfcopyfont)");
    }
    int32_t extra = ls ? round_mul_div(src->param[5], letterspace, 1000) : 0;
    for (size_t i = 1; i < s->nfonts; ++i) {
        const Font *e = s->fonts[i];
        if (e->src1 == f + 1 && e->copy_key == key && e->is_ls == ls && e->letterspace == letterspace && e->ls_extra == extra && !e->base1) return (long)i;
    }
    Font *x = font_dup(src);
    x->src1 = (int32_t)f + 1;
    x->copy_key = (int32_t)key;
    x->is_ls = ls;
    x->letterspace = letterspace;
    x->ls_extra = extra;
    x->base1 = 0;
    x->ratio = 0;
    if (ls) {
        char buf[32];
        snprintf(buf, sizeof buf, "%s%dls", letterspace > 0 ? "+" : "", letterspace);
        free(x->name);
        x->name = xmalloc(strlen(src->name) + strlen(buf) + 1);
        sprintf(x->name, "%s%s", src->name, buf);
        int nchars = x->ec >= x->bc ? x->ec - x->bc + 1 : 0;
        for (int i = 0; i < nchars; ++i)
            if (x->info[i].exists) x->info[i].wd = (int32_t)((uint32_t)x->info[i].wd + (uint32_t)extra);
    }
    return fonts_append(s, x);
}

/* Copy the mutable metric cells, not just the immutable TFM snapshot.
 * Extended parameters occupy a disjoint range of the tracked arena. */
static void duplicate_font_parameters(TexState *s, long source, long target) {
    long count = (long)cell_get(s, FONTPAR_CELL(source, FP_COUNT));
    long source_base = 0;
    long target_base = 0;
    if (count > FP_MAXPARAM) {
        source_base = (long)cell_get(s, FONTPAR_CELL(source, FP_BIGBASE)) - 1;
        target_base = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONTBIG_TOP));
        long end = target_base + count - FP_MAXPARAM;
        if (end >= (long)FONTBIG_MAX) {
            overflow(s, "font memory", 8000000);
        }
        cell_set(s, CELL(REGION_PSEUDO, PS_FONTBIG_TOP), end, true);
        cell_set(s, FONTPAR_CELL(target, FP_BIGBASE), target_base + 1, true);
    }
    cell_set(s, FONTPAR_CELL(target, FP_COUNT), count, true);
    for (long i = 1; i <= count; ++i) {
        Cell from;
        Cell to;
        if (i <= FP_MAXPARAM) {
            from = FONTPAR_CELL(source, i);
            to = FONTPAR_CELL(target, i);
        } else {
            from = CELL(REGION_FONTBIG, (uint32_t)(source_base + i - FP_MAXPARAM - 1));
            to = CELL(REGION_FONTBIG, (uint32_t)(target_base + i - FP_MAXPARAM - 1));
        }
        cell_set(s, to, cell_get(s, from), true);
    }
    cell_set(s, FONTPAR_CELL(target, FP_HYPHEN), cell_get(s, FONTPAR_CELL(source, FP_HYPHEN)), true);
    cell_set(s, FONTPAR_CELL(target, FP_SKEW), cell_get(s, FONTPAR_CELL(source, FP_SKEW)), true);
    cell_set(s, FONTEXP_CELL(target, FX_NOLIG), cell_get(s, FONTEXP_CELL(source, FX_NOLIG)), true);
    for (int c = 0; c < 256; ++c) {
        cell_set(s, FONTCODE_CELL(target, FC_TAGCLR, c), cell_get(s, FONTCODE_CELL(source, FC_TAGCLR, c)), true);
    }
}

void copy_font_command(TexState *s, bool global, bool letterspace) {
    get_r_token(s);
    NameId name = s->cur_cs;
    long identifier = fid_text_of_cs(s, name);
    cell_assign(s, CELL(REGION_MEANING, name), MEANING_MAKE(CMD_SET_FONT, 0), global);
    scan_optional_equals(s);
    scan_font_ident(s);
    long source = s->cur_val;
    if (!letterspace) {
        if (cell_get(s, FONTEXP_CELL(source, FX_STEP)) != 0 || font_of(s, source)->base1 != 0) {
            pdf_fatal_error(s, "\\pdfcopyfont", "cannot copy an expanded font");
        }
        if (font_of(s, source)->is_ls) {
            pdf_fatal_error(s, "\\pdfcopyfont", "cannot copy a letterspaced font");
        }
    }
    long spacing = 0;
    if (letterspace) {
        spacing = scan_int(s);
        if (spacing < -1000) {
            spacing = -1000;
        } else if (spacing > 1000) {
            spacing = 1000;
        }
        if (source == 0) {
            /* pdfTeX itself ends with an arithmetic fault here, so there is no behaviour to reproduce */
            tex_unsupported(s, "\\letterspacefont of \\nullfont");
        }
        if (font_of(s, source)->is_ls) {
            /* pdfTeX loads the new font by the name of the old one ("cmr10+50ls"), which has no metric file. The message has
             * the size even when it is the design size. (pdfTeX then also appends the new amount to the name of the null
             * font; that is not reproduced, see docs/tex-core-deviations.md.) */
            print_err(s, "Font ");
            print_cs_plain(s, name);
            print_char(s, '=');
            print_file_name(s, font_of(s, source)->name);
            print_str(s, " at ");
            print_scaled(s, font_of(s, source)->size);
            print_str(s, "pt not loadable: Metric (TFM) file not found");
            error_end(s);
            /* the control sequence stays the null font, which is known by this name from now on */
            cell_set(s, FONTPAR_CELL(0, FP_IDTEXT), identifier, true);
            return;
        }
    }
    long key = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONT_PTR)) + 1;
    if (key >= MAX_FONTS) {
        overflow(s, "font memory", MAX_FONTS);
    }
    long target = font_copy(s, source, key, letterspace, (int)spacing);
    font_register(s, target);
    if (!letterspace) {
        duplicate_font_parameters(s, source, target);
    }
    cell_set(s, FONTPAR_CELL(target, FP_IDTEXT), identifier, true);
    cell_assign(s, CELL(REGION_MEANING, name), MEANING_MAKE(CMD_SET_FONT, target), global);
}
