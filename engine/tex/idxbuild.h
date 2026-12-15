/* nuindex in a build, and the `nutex nuindex` command (idxbuild.c). */
#ifndef NUTEX_TEX_IDXBUILD_H
#define NUTEX_TEX_IDXBUILD_H

#include <stdbool.h>

/* `nutex nuindex [options] FILE.idx ...`: nuindex alone (nuindex.h), with makeindex's options and -U: its terminal text on stderr
 * (the index on stdout with -i and no -o), its files, its exit status (4 when a style of the TeX tree cannot be fetched). -L sorts by
 * the Unicode collation of the process's locale (LC_ALL, LC_COLLATE, LANG), and as makeindex does in the C and POSIX locales. */
int nuindex_cli(int count, char **args);

/* The build's part (record_int.h has the declarations that need a Rec): idx_after_pass, idx_build_end, idx_output and
 * idx_state_free. */

#endif

