/* The outlines of a Type 1 font's glyphs (t1outline.c; docs/tex-core-roadmap.md 5.75): its charstrings run as a rasteriser would
 * run them, with the hints left out, into path commands in the font's units (y up). The glyph output of `nutex serve`
 * (glyphs.c) sends them to the client once per font. */
#ifndef NUTEX_TEX_T1OUTLINE_H
#define NUTEX_TEX_T1OUTLINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "t1subset.h"

/* The commands of a path and the coordinates each takes: moveto and lineto 2, curveto 6 (two control points and the end point),
 * closepath none. Every subpath starts with a moveto and is ended by a closepath. */
enum { T1_PATH_MOVE = 0, T1_PATH_LINE = 1, T1_PATH_CURVE = 2, T1_PATH_CLOSE = 3 };

/* A path made of the outlines of several glyphs, one after the other. */
typedef struct {
    uint8_t *cmds;
    size_t ncmds, cmds_cap;
    float *coords;
    size_t ncoords, coords_cap;
} T1Path;

/* Appends the outline of `glyph` (a charstring of `program`) to `path` and sets *advance to its width (hsbw or sbw). False, with
 * a message naming the font file and the glyph in `error`, when the charstring cannot be run; the path is then as it was. */
bool t1_glyph_outline(const T1Program *program, const T1Charstring *glyph, const char *file_name, T1Path *path, double *advance,
                      char *error, size_t error_cap);
void t1_path_free(T1Path *path);

#endif
