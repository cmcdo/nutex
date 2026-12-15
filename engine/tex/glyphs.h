/* Glyph pages for a `nutex serve` client (glyphs.c; docs/nutex.md "Glyph pages"; docs/tex-core-roadmap.md 5.75): a shipped page as
 * positioned glyphs, rules and fill colours, and each font's outlines in a file of its own, sent once per server process. */
#ifndef NUTEX_TEX_GLYPHS_H
#define NUTEX_TEX_GLYPHS_H

#include <stdbool.h>
#include <stddef.h>

struct TexState;
struct PdfItem;

typedef enum {
    GLYPHS_SENT,                    /* the glyph file is written (*path is it) and the fonts it names are announced */
    GLYPHS_FALLBACK,                /* the page holds something the format cannot express: send the page's PDF instead */
    GLYPHS_FAILED                   /* a file could not be written (said on stderr): send nothing */
} GlyphsResult;

/* Writes page n (`page`, shipped by state s) to STEM.glyphs-N.bin, announcing first on stdout ("font id=F key=K file=PATH") each
 * font it uses that this process has not announced. *path is allocated when GLYPHS_SENT. */
GlyphsResult glyphs_page_send(struct TexState *s, const struct PdfItem *page, const char *stem, long n, char **path);
/* The answer to the `fonts` request: every font announced so far, again, then "fonts count=N". */
void glyphs_fonts_again(void);
/* The state s is going: what was found out about its fonts goes with it (the announced fonts stay). */
void glyphs_state_gone(const struct TexState *s);
/* Forgets the fonts announced (the server is ending: their files, and the glyph pages', are removed by pagefiles_end). */
void glyphs_close(void);

#endif
