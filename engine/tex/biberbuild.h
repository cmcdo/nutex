/* Biber in a build (biberbuild.c): what latexmk does when a pass of LaTeX writes a .bcf. */
#ifndef NUTEX_TEX_BIBERBUILD_H
#define NUTEX_TEX_BIBERBUILD_H

#include <stdbool.h>

typedef struct BiberBuild BiberBuild;

/* After a kept pass of the job `jobname` (files in `output_dir`, NULL: the working directory) that asks no BibTeX for a
 * bibliography: when the pass wrote JOB.bcf, Biber runs (again only when something it read has changed) and stages JOB.bbl
 * and JOB.blg (stage.h); *bbl_changed says that the .bbl the build sees changed (another pass). When the pass wrote no .bcf, a
 * .bbl and .blg of NuTeX's Biber are staged as removed, as a cold build would not make them. Returns what the build's exit status
 * gets: 0, 1 (Biber's error, or a feature not implemented, or the files could not be staged) or 4 (a file of the TeX tree could
 * not be fetched). */
int biber_after_pass(BiberBuild **state, const char *jobname, const char *output_dir, bool bcf_written, bool *bbl_changed);
/* A build (all its passes) begins: what Biber says is printed once in it. */
void biber_build_begin(BiberBuild *state);
/* A build ends: `good`, its files were committed, and its last run of Biber is the one to compare with; else the run of the last
 * good build, whose files are still on disk, is that one again. */
void biber_build_end(BiberBuild *state, bool good);
void biber_build_free(BiberBuild *state);

/* `nutex biber [--output-directory DIR] FILE.bcf`: NuTeX's Biber alone, as the biber program: the .bbl and the .blg beside the
 * control file (or in DIR), Biber's terminal text on stdout, its exit status (0, or 2 for an error; 4 when a file of the tree
 * cannot be fetched). */
int biber_cli(const char *bcf_name, const char *output_dir);

#endif
