/* The native fonts of a Unicode document in the PDF (pdfotf.c): each as XeTeX's xdvipdfmx writes an OpenType or TrueType font, a
 * Type 0 font with the encoding Identity-H whose codes are the glyph ids of the font file, a CIDFont (CIDFontType2 for TrueType
 * outlines, CIDFontType0 for CFF ones) with the advance of every glyph shown in /W, a font descriptor, the font program subset by
 * harfbuzz-subset with the glyph ids kept, and a ToUnicode CMap. */
#ifndef NUTEX_TEX_PDFOTF_H
#define NUTEX_TEX_PDFOTF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "state.h"
#include "util.h"

enum { OTF_GLYPH_BITS = 65536 / 8 };    /* the bytes of a set of glyph ids */
enum { OTF_OBJECTS = 5 };               /* the objects of a native font */

/* The objects of native font f, numbered from first_object (the Type 0 font, the one the pages name), appended to `out` with
 * offsets[k] where object first_object + k begins (relative to out's length on entry). `used` holds a bit for each glyph id the
 * pages show (OTF_GLYPH_BITS bytes); `level` is \pdfcompresslevel. False with the reason when the font program cannot be subset. */
bool otf_font_write(TexState *s, long f, const uint8_t *used, size_t first_object, int level, StrBuf *out, size_t *offsets,
                    char *error, size_t error_cap);
/* The width of glyph gid of native font f as /W gives it, in tenths of a thousandth of the em (the unit pdfout.c's /Widths use) */
long otf_width_tenths(const struct Font *f, uint32_t gid);

#endif
