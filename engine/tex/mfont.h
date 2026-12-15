/* Fonts that only METAFONT makes: the TFM and PK files that kpathsea's mktextfm and mktexpk make for pdfTeX when the tree has a
 * font's METAFONT source and not the file asked for, made inside NuTeX by its METAFONT (mf.h) and GFtoPK (gftopk.h).
 *
 * As in TeX Live: the source is looked for as METAFONT's MFINPUTS has it (the working directory, then metafont/ and fonts/source/ of
 * the tree); the base is plain METAFONT with modes.mf, made from the tree the first time it is needed (fmtutil's mf.base); a TFM
 * file is made as mktextfm makes it (`\mode:=ljfour; mag:=1; nonstopmode; input NAME', 600 dpi), a PK file at DPI for a base
 * resolution BDPI as mktexpk does (the mode for BDPI from mktexpk's table, `mag:=D+R/BDPI' as kpathsea writes it), and a run
 * counts as made when METAFONT's only errors are the three that mktexpk lets pass (Strange path, bad pos, angle(0,0)) and it
 * wrote the file. Every file a run reads is read through the recorder (read_file_any, manifest_note), so an edit of a source in
 * the working directory makes the font again.
 *
 * The files made are cached in the cache directory (mf/), each entry immutable and named by the digest of its whole identity:
 * what was asked (the command line, the kind), the versions of METAFONT and GFtoPK, the bytes of the base's sources and the bytes
 * of every file the run read (or that it looked for and did not find). An entry is used only when all of that is compared equal,
 * byte for byte, to what the same lookups find now. */
#ifndef NUTEX_TEX_MFONT_H
#define NUTEX_TEX_MFONT_H

#include <stddef.h>
#include <stdint.h>

struct TexState;

typedef enum {
    MFONT_MADE,         /* the file is in *data */
    MFONT_NO_SOURCE,    /* there is no NAME.mf: kpathsea would not run METAFONT */
    MFONT_FAILED        /* METAFONT ran and did not make it (an error it does not let pass, or no such file written) */
} MfontStatus;

/* The TFM file of font `name`, as mktextfm makes it. */
MfontStatus mfont_tfm(struct TexState *s, const char *name, uint8_t **data, size_t *length);
/* The PK file of font `name` at `dpi` for the base resolution `bdpi`, as mktexpk makes it; *mode is the mode it was made in
 * (a static string), for the name of the file. */
MfontStatus mfont_pk(struct TexState *s, const char *name, long bdpi, long dpi, uint8_t **data, size_t *length, const char **mode);

#endif
