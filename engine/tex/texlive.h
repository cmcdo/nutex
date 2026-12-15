/* The TeX tree NuTeX fetches from TeX Live (texlive.c): a pinned catalogue of TeX Live 2026, and the packages of it that documents
 * have needed, installed under the cache directory. tree.c answers every lookup from the catalogue and calls texlive_ensure before
 * a file found is read. */
#ifndef NUTEX_TEX_TEXLIVE_H
#define NUTEX_TEX_TEXLIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TEXLIVE_RELEASE "2026"

/* A TFM font and the package whose map file gives its pdftex.map line (texlive_routes.h). */
typedef struct {
    const char *font;
    const char *package;
} TexliveRoute;

/* Called when packages are about to be downloaded: their names (space separated) and their total size in bytes. */
typedef void (*TexliveProgress)(void *context, const char *packages, uint64_t bytes);

/* Makes sure a catalogue is pinned (fetching TeX Live's on first use) and loads what a lookup needs. False with the reason. */
bool texlive_prepare(char *why, size_t why_size);
/* The roots of the tree, "SNAPSHOT/texmf-var:SNAPSHOT/texmf-dist", once texlive_prepare succeeded; else NULL. */
const char *texlive_roots(void);
/* The pinned snapshot's id ("2026-rREVISION-HASH"), once texlive_prepare succeeded; else NULL. */
const char *texlive_snapshot_id(void);
/* Told of each file of the tree under `sub` by texlive_list: its root (0 texmf-var, 1 texmf-dist, as in texlive_roots), its rank
 * (pdfLaTeX's TEXINPUTS order under tex/: 0 latex, 1 generic, 2 the rest; 2 elsewhere), its path under ROOT/SUB and its owner (a
 * package, or "@NAME" for a file NuTeX makes). */
typedef void (*TexliveVisit)(void *context, int root, int rank, const char *rest, const char *owner);
/* Every file of the catalogue under `sub` (tex, fonts/tfm, ...), whether its package is installed or not, for tree.c's index;
 * tex/latex-dev, which pdfLaTeX never searches, is left out. False with the reason (the catalogue cannot be read). */
bool texlive_list(const char *sub, TexliveVisit visit, void *context, char *why, size_t why_size);
/* Where tree.c keeps the index of `sub` (in the snapshot). A new string; NULL before texlive_prepare. */
char *texlive_index_path(const char *sub);
/* Makes the file of `owner` present: a package (installed with its dependencies when it is not yet) or a generated file ("@NAME").
 * `file` is the file that is wanted, for the error message. False with the reason (naming the file, the package and the cause). */
bool texlive_ensure(const char *owner, const char *file, char *why, size_t why_size);
/* Makes the packages present whose map files give the pdftex.map line of the TFM font `font`: `tfm_owner` (the package of its TFM
 * file, or NULL) and the package texlive_routes.h names for it. False with the reason. */
bool texlive_font_map(const char *font, const char *tfm_owner, char *why, size_t why_size);
/* Before the format `format` (pdflatex, xelatex) is built: fetches at once, side by side, the packages its build reads, as the
 * record of its last build (texlive_record_format) and the catalogue (the format's "fmttriggers", its .ini file, the packages of
 * every language when its patterns come from language.dat) say. Starts noting the packages read. False with the reason. */
bool texlive_prefetch_format(const char *format, char *why, size_t why_size);
/* After the format `format` was built: keeps the packages its build read as its record. */
void texlive_record_format(const char *format);
/* How many times a package became present for this process: pdftex.map may have more lines after it changes. */
unsigned long texlive_generation(void);
void texlive_set_progress(TexliveProgress progress, void *context);
/* Ends the threads the downloads left (libcurl's resolver), keeping the mirror they go to (fetch_quiet): before a fork, solo.c. */
void texlive_threads_stop(void);
/* `nutex update`: fetches the repository's current catalogue and pins it; the packages of the old one stay. 0 on success. */
int texlive_update(void);
/* `nutex texlive-verify FILE SIGNATURE`: checks an OpenPGP signature of FILE with TeX Live's key (for the tests). 0 when valid. */
int texlive_verify_cli(const char *file, const char *signature);

#endif
