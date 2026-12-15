/* Bitmap (PK) fonts in the PDF, as pdfTeX writes them (writet3.c, writepk): a font that pdftex.map does not name is a Type 3 font
 * made from its PK file at the resolution pdfTeX asks kpathsea for. The PK file comes from the TeX tree (fonts/pk) or is made by
 * METAFONT as mktexpk makes it (mfont.h). */
#ifndef NUTEX_TEX_PDFPK_H
#define NUTEX_TEX_PDFPK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

struct TexState;
struct TreeIndex;

/* The PK files met so far: identity data of the process's PDF state (pdfout.c). */
typedef struct PkTable PkTable;
void pk_table_free(PkTable *table);

/* The PK file of font `name` at `dpi` (`bdpi` the fixed PK resolution): the tree's, else METAFONT's. True with its bytes, which
 * stay in the table. Reads are those of a lookup (noted for the recorder). */
bool pk_table_get(struct TexState *s, PkTable **table, struct TreeIndex **pk_tree, const char *name, long bdpi, long dpi,
                  const uint8_t **data, size_t *length);

/* Where the PK file of font `name` at `dpi` that the table holds was found (the name of the file alone for one METAFONT made), or
 * NULL when it holds none. */
const char *pk_table_path(const PkTable *table, const char *name, long dpi);
/* The PK file of font `name` at `dpi` that the table holds (the last lookup's), without a lookup; false when it holds none. */
bool pk_table_find(const PkTable *table, const char *name, long dpi, const uint8_t **data, size_t *length);

/* What writet3 needs of one font. */
typedef struct {
    const uint8_t *pk;          /* the PK file */
    size_t pk_length;
    uint8_t chars[32];          /* the character codes the pages show (pdfTeX's pdf_char_marked) */
    int bc, ec;                 /* the font's first and last character codes (TFM) */
    int32_t width_sp[256];      /* the TFM width of each code (0 for none) */
    int64_t size_sp;            /* the font's size (pdf_font_size) */
    long resolution;            /* the fixed PK resolution (\pdfpkresolution) */
    int digits;                 /* the fixed decimal digits (\pdfdecimaldigits) */
    int level;                  /* \pdfcompresslevel of the streams */
    long name_number;           /* the number of its /Name, /F<n> */
    size_t first_object;        /* the number of the font dictionary; the others follow it */
    const uint8_t *attr;        /* the \\pdffontattr text of the font (written after /Name), attr_length bytes; NULL for none */
    size_t attr_length;
} PkType3;

/* The objects of the font: the dictionary, /Widths, /Encoding, /CharProcs, then a stream for each glyph shown that the PK file has.
 * False with what is wrong with the PK file in `error`. */
bool pk_type3_objects(const PkType3 *font, size_t *objects, char *error, size_t error_size);
/* The objects, numbered from first_object, appended to `out`; offsets[k] (k < the count above) where object first_object + k
 * begins within what was appended. */
bool pk_type3_write(const PkType3 *font, StrBuf *out, size_t *offsets, char *error, size_t error_size);

/* How far a glyph of TFM width w moves the pen in a PK font of the given size (pdfTeX's getpkcharwidth). */
int64_t pk_char_advance_sp(int64_t w, int64_t size_sp, long resolution, int digits);

#endif
