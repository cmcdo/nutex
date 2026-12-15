/* The encodings of the fonts of included PDF figures, as xpdf reads them for pdfTeX (Gfx8BitFont, FoFiType1, FoFiType1C).
 *
 * pdfTeX replaces a Type 1 font that a figure embeds by its own program of the same name (copyFont, pdfimport.c and pdfout.c) and
 * gives the font dictionary a new /Encoding: the /Differences of the encoding xpdf finds for the font. That encoding starts from
 * the base encoding the font's /Encoding names, or else the encoding of the embedded program (the /Encoding of a Type 1 program's
 * clear text, the encoding of a CFF one), or else the standard encoding, and takes the font's /Differences over it. The programs
 * are untrusted input: every offset and length is checked. */
#ifndef NUTEX_TEX_FIGFONT_H
#define NUTEX_TEX_FIGFONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    FIG_BASE_STANDARD,
    FIG_BASE_WINANSI,
    FIG_BASE_MACROMAN,
} FigBase;

/* The glyph name of a code in one of xpdf's base encodings, or NULL. */
const char *figfont_base_name(FigBase base, int code);

/* FoFiType1's encoding of a Type 1 program (the decoded /FontFile stream): true when its clear text has an /Encoding, with
 * names[c] allocated for every code it names (NULL for the others); false when it has none (names all NULL). */
bool figfont_type1_encoding(const uint8_t *program, size_t length, char *names[256]);

typedef enum {
    FIG_CFF_OK,                     /* names[] holds the encoding */
    FIG_CFF_BAD,                    /* the program does not parse: xpdf takes no encoding from it */
    FIG_CFF_UNSUPPORTED,            /* an expert encoding or character set, which NuTeX does not have (DEVIATIONS.md) */
} FigCff;

/* FoFiType1C's encoding of a CFF program (the decoded /FontFile3 stream of subtype Type1C), names[c] allocated or NULL. */
FigCff figfont_cff_encoding(const uint8_t *cff, size_t length, char *names[256]);

void figfont_names_free(char *names[256]);

#endif
