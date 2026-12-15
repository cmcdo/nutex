/* Installed fonts by name (otnames.c): XeTeX's XeTeXFontMgr over the fonts fontconfig would list for it, read here from the name,
 * OS/2, head and post tables of the font files themselves. The directories are fonts/opentype and fonts/truetype of each root of
 * NUTEX_TEXMF, then the system's font directories; like the TeX tree they are taken not to change while NuTeX runs. */
#ifndef NUTEX_TEX_OTNAMES_H
#define NUTEX_TEX_OTNAMES_H

#include <stdbool.h>
#include <stdint.h>

#include "state.h"

typedef struct {
    uint32_t blob;              /* the bytes of the file */
    int index;                  /* the face in it */
    char *path;                 /* malloc'd */
    char *full_name;            /* the face's full name (XeTeX's getFullName), malloc'd */
} OtNameMatch;

/* findFontByName: the face of `name` with the variant `var` ("B", "I", "BI", "S=12", ...; NULL for none) applied, its optical size
 * chosen for `size_pt` (the size the font is loaded at, in points; negative for none: the face's design size), which an S= in the
 * variant overrides. False when no installed font has that name. */
bool otnames_find(TexState *s, const char *name, const char *var, double size_pt, OtNameMatch *out);

#endif
