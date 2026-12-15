/* GFtoPK inside NuTeX: Knuth's gftopk.web (version 2.4) translated to C by tools/web2c.py (gftopk_web.c), run on a GF file in
 * memory (gftopk.c). It packs what METAFONT writes into the PK file that pdfTeX reads, as TeX Live's gftopk does. */
#ifndef NUTEX_TEX_GFTOPK_H
#define NUTEX_TEX_GFTOPK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Packs the GF file gf (gf_len bytes): true with the PK file in *pk (malloc'd, *pk_len bytes); false when the GF file is bad,
 * with GFtoPK's message in why. Runs are serialised: GFtoPK's state is the static state of gftopk_web.c. */
bool gftopk_run(const uint8_t *gf, size_t gf_len, uint8_t **pk, size_t *pk_len, char *why, size_t why_size);

#endif
