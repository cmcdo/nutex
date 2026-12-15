/* The diagnostics of a build for a `nutex serve` client (diag.c; docs/nutex.md "Diagnostics"; docs/tex-core-roadmap.md 5.81): the
 * errors, warnings and bad boxes of the transcript the build wrote, one line each, with the file and the line they name. */
#ifndef NUTEX_TEX_DIAG_H
#define NUTEX_TEX_DIAG_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

/* Writes the diagnostics block of the transcript at `path` on `out`: one "diag ..." line per diagnostic, then
 * "diags count=N more=M"; or "diags none" when `path` is NULL (the build wrote no transcript) or the transcript cannot be read
 * (said on stderr). `max_print_line` is the width at which the engine broke the transcript's lines. */
void diag_send(FILE *out, const char *path, int max_print_line);
/* The same for the transcript so far of a build that has paused (docs/tex-core-roadmap.md 5.84): the closing line is
 * "diags count=N more=M partial=1 file=F line=L", F (percent-encoded, empty when not known) and L the file and line it has read to. */
void diag_send_partial(FILE *out, const uint8_t *data, size_t length, int max_print_line, const char *file, long line);

#endif
