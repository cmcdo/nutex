/* Loaded fonts (roadmap 4.5). A Font is identity data: the decoded TFM file for one (name, file
 * content, size). Which fonts a timeline has loaded, their numbering, parameters and the
 * identifier text are cells (FONTSEL order cells, FONTPAR, PS_FONT_PTR). */
#ifndef NUTEX_TEX_FONT_H
#define NUTEX_TEX_FONT_H

#include "state.h"

typedef struct { int32_t wd, ht, dp, ic; uint8_t tag, rem; bool exists; } CharInfo;
typedef struct { uint8_t skip, next, op, rem; } LigKern;
typedef struct { uint8_t top, mid, bot, rep; } Exten;
enum { NO_TAG, LIG_TAG, LIST_TAG, EXT_TAG };
#define NON_CHAR 256

typedef struct Font {
    char *name;                 /* file name without extension, as written after \\font */
    char *area;                 /* directory part of the name as written, with its slash */
    int32_t size, dsize;
    uint32_t blob;              /* content id of the TFM file */
    bool from_tree;             /* the bytes are those of the TeX tree's file of this name (font_load_hidden reuses it when no file of
                                   the working directory or of this run shadows that one) */
    int bc, ec;                 /* ec < bc: no characters */
    int np;                     /* parameters the file provides (at least 7) */
    int32_t *param;             /* param[n-1] for n = 1..np */
    CharInfo *info;
    LigKern *lk; int nl;
    int32_t *kerns; int nk;
    Exten *ext; int ne;
    long bchar_label;           /* index into lk, or -1 (TeX's non_address) */
    int bchar, false_bchar;     /* 0..255, or NON_CHAR */
    Node *glyph[256];           /* character nodes, shared: made on first use */
    NameId cs;                  /* the hidden control sequence that stands for the font in \\the\\font, or NAME_NONE */
    /* pdfTeX (M11): an expanded instance of a font has base1 = the font it was made from plus one (0 for every other font)
     * and its expansion ratio in thousandths; its char widths are the base's scaled. Copies (\\pdfcopyfont) and letterspaced
     * fonts are ordinary entries with their own number; src1 is the font they were made from plus one, copy_key the position
     * in the timeline that makes the entry unique, and letterspace the amount (thousandths of the size) a letterspaced font
     * adds to every width (ls_extra, in sp; both 0 for other fonts). */
    int32_t base1, ratio, src1, copy_key, letterspace, ls_extra, is_ls;
    int32_t *expmap;            /* instances of this font by ratio + EXP_OFFSET: font id + 1, 0 = not made yet */
    /* pdfTeX's auto_expand_vf: an expanded virtual font has expanded fonts of its own for its font definitions, made afresh for it and
     * not shared with any other font (auto_expand_font), so a glyph of one is in another font than the same glyph of the
     * shared instance or of another virtual font's (it ends the TJ array, pdf_begin_string). Such an instance has base1 and ratio
     * as any other, vf1 = the expanded virtual font plus one and vf_local = the index of the definition (both 0 for every other
     * font). vf_locals, on the expanded virtual font: its instances by index (font id + 1, 0 = not made yet; vf_nlocals of them),
     * made again from the table when it is NULL, as expmap is. */
    int32_t vf1, vf_local;
    int32_t *vf_locals;
    int32_t vf_nlocals;
    /* XeTeX's native fonts (otfont.h): an OpenType or TrueType font of a Unicode document, NULL for a TFM font. A native font has no
     * characters of its own (bc > ec): its text is shaped into native word nodes (native.c). Its name is XeTeX's font_name (the
     * specification of a file, the full name of an installed face) and its area is empty; blob is the font file's. */
    struct OtFont *ot;
} Font;
#define EXP_OFFSET 1000
#define EXP_RANGE 3001

/* pdfTeX's font expansion and protrusion (font.c, pdfexp.c) */
long font_expanded(TexState *s, long f, int ratio);            /* the instance of f at `ratio` (f itself for 0) */
/* the instance of `real` at the ratio of the expanded virtual font vf for its font definition `local` (of `nlocals`) */
long font_vf_expanded(TexState *s, long vf, long local, long nlocals, long real);
long font_root(const TexState *s, long f);
void font_expansion_claim(TexState *s, long f, int ratio);      /* f needs its instance at `ratio`: pdfTeX's shared instance takes its name */
bool font_pair_kern(const Font *F, int c1, int c2, int32_t *kern);       /* the kern of a pair of characters of a font (pdfexp.c) */
/* \pdfnoligatures and \tagcode: has the ligature/kern program of character c of font f been taken away? */
static inline bool font_tag_cleared_with(TexState *s, long f, Value nolig, int c) {      /* nolig: the FX_NOLIG cell of f, read once by the caller */
    return nolig == 1 || (nolig == 2 && cell_get(s, FONTCODE_CELL(f, FC_TAGCLR, c)) != 0);
}
static inline bool font_tag_cleared(TexState *s, long f, int c) {
    return font_tag_cleared_with(s, f, cell_get(s, FONTEXP_CELL(f, FX_NOLIG)), c);
}
void copy_font_command(TexState *s, bool global, bool letterspace);
long font_copy(TexState *s, long f, long key, bool ls, int letterspace);
int32_t font_letterspace_move(const TexState *s, long font);    /* the move before and after a glyph of a letterspaced font */   /* \\pdfcopyfont or \\letterspacefont */
static inline long font_base(const TexState *s, long f) { return s->fonts[f]->base1 ? s->fonts[f]->base1 - 1 : f; }
long font_load_hidden(TexState *s, const char *area, const char *name, long size);   /* font.c: for the packets of a virtual font */

static inline const Font *font_of(const TexState *s, long f) { return s->fonts[f]; }
static inline const CharInfo *font_info_of(const Font *f, int c) {
    return (c >= f->bc && c <= f->ec) ? &f->info[c - f->bc] : NULL;
}
static inline bool font_has_char(const Font *f, int c) {
    const CharInfo *i = font_info_of(f, c);
    return i && i->exists;
}

#endif
