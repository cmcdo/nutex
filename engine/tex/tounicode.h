/* ToUnicode CMaps: what pdfTeX writes for a font when \pdfgentounicode is above zero (docs/tex-core-roadmap.md, 5.29).
 *
 * The CMap of a font covers all 256 character codes of its encoding, whether the document shows them or not. Each code means a
 * glyph name (from the .enc file, or the font program's own encoding); the name is turned into Unicode text by the table that
 * \pdfglyphtounicode fills, then by the `uniXXXX` and `uXXXX` forms, with the rules of pdfTeX's writefont.c: the name is cut at
 * its first dot, split at its underscores into the parts of a ligature, and each part is looked up. */
#ifndef NUTEX_TEX_TOUNICODE_H
#define NUTEX_TEX_TOUNICODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "state.h"

/* One name of the glyph table and the text of its value, as \pdfglyphtounicode was given it. The value is empty for a name that was
 * given a number out of range: pdfTeX warns and leaves the name in the table with no text. */
typedef struct {
    const char *name;
    const char *value;
} GlyphEntry;

/* Entries sorted by name, each name once. A name that is not in `entries` is looked for in `fallback`, when there is one. */
typedef struct GlyphTable {
    const GlyphEntry *entries;
    size_t count;
    const struct GlyphTable *fallback;
} GlyphTable;

typedef enum {
    GLYPH_VALUE_OK,
    GLYPH_VALUE_INVALID,        /* not a list of upper-case hexadecimal numbers */
    GLYPH_VALUE_OUT_OF_RANGE    /* a single number above 10FFFF */
} GlyphValueStatus;

/* Whether `value` is what \pdfglyphtounicode accepts: hexadecimal numbers (digits 0-9 and A-F) separated by spaces; a single
 * number is a code point and must be at most 10FFFF; several are kept as they are written. */
GlyphValueStatus glyph_value_check(const char *value);

/* The first number of a valid value as pdfTeX's strtol reads it (it does not go above the largest long), for the message about a
 * number out of range. */
unsigned long glyph_value_first_number(const char *value);

/* Sorts `entries` by name, and where a name occurs more than once keeps the last of its occurrences. Returns the new count. */
size_t glyph_entries_sort_unique(GlyphEntry *entries, size_t count);

/* Appends the CMap of a font to `out`. `tfm_name` is the font's TFM name (an entry of the table can be specific to it); `ordering`
 * is the TFM name and the name of the font's .enc file (or "builtin"), and the CMap is named TeX-<ordering>-0. glyph_names[c] is the
 * glyph name of code c, or NULL for none. */
void tounicode_cmap(StrBuf *out, const char *tfm_name, const char *ordering, const char *const glyph_names[256], const GlyphTable *table);

#endif
