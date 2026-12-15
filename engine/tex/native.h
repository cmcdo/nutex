/* XeTeX's native word and glyph nodes (native.c): the text of a native font (otfont.h) in a horizontal list.
 *
 * A native word is a whatsit of subtype WS_NATIVE_WORD: `font` is its font, `text` its characters in UTF-8 and width, height and
 * depth XeTeX's measure of them (set_native_metrics). Its glyphs are not kept in the node: shaping is a function of the font and the
 * text, so the PDF writer shapes the word again (native_shape). A native glyph (\XeTeXglyph) is a whatsit of subtype
 * WS_NATIVE_GLYPH with the glyph id in `chr`. Both have the dimensions of a box in hpack and the line breaker, as in XeTeX. */
#ifndef NUTEX_TEX_NATIVE_H
#define NUTEX_TEX_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "state.h"
#include "otfont.h"

static inline bool native_is_word(const Node *p) {
    return p->type == N_WHATSIT && p->subtype == WS_NATIVE_WORD;
}
static inline bool native_is_glyph(const Node *p) {
    return p->type == N_WHATSIT && p->subtype == WS_NATIVE_GLYPH;
}
/* whether a node is a whatsit with a width: a native word or glyph */
static inline bool native_has_width(const Node *p) {
    return p->type == N_WHATSIT && (p->subtype == WS_NATIVE_WORD || p->subtype == WS_NATIVE_GLYPH);
}
static inline bool font_is_native(const TexState *s, long f) {
    return s->fonts[f]->ot != NULL;
}

/* A native word of font f with `len` UTF-16 code units of text, measured (new_native_word_node and set_native_metrics). */
Node *native_word_new(TexState *s, long f, const uint16_t *text, size_t len);
/* \XeTeXglyph: a native glyph of font f, measured (set_native_glyph_metrics) */
Node *native_glyph_new(TexState *s, long f, uint32_t gid);
/* new_native_character: one character, through the font's mapping when it has one */
Node *native_character(TexState *s, long f, uint32_t c);
/* the text of a native word in UTF-16 code units (malloc'd) */
uint16_t *native_text(const Node *p, size_t *len);
/* The main loop for a native font (XeTeX's collect_native): cur_chr and the characters that follow it become native words. Returns
 * with the token that ended them in cur_cmd and cur_chr, to be done next. */
bool native_chars(TexState *s, uint32_t first_col);
/* \showbox and short_display of a native word or glyph */
void native_show(TexState *s, const Node *p);
void native_short_display(TexState *s, const Node *p);
/* The glyphs of a native word as the PDF writer places them (positions relative to the word's reference point) */
void native_shape(TexState *s, const Node *p, OtShaped *out);
/* hpack's merge of the native word items[i] with the pieces of its font that follow it (directly or after a discretionary each),
 * k being what is left of the replace count of the discretionary before it: the merged word, measured again, with *end the index
 * after the chain; NULL when there is nothing to merge (*end is i + 1). */
Node *native_merge_chain(TexState *s, Node *const *items, size_t count, size_t i, int k, size_t *end);
/* The glyph at one end of a native word (side 0: its first, 1: its last), as XeTeX's get_native_word_cp takes it; -1 when the word
 * has no glyphs */
long native_edge_glyph(TexState *s, const Node *p, int side);
/* The italic correction XeTeX gives a native word or glyph (\/ after it) */
int32_t native_italic_correction(TexState *s, const Node *p);

#endif
