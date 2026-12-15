/* The file system as NuTeX's Biber (the nutex-biber library, biber/) sees it (biberio.c): every question a run asks through
 * its NbIo (does this path exist, is this file empty, what does it hold, where does kpsewhich find this name) is answered here
 * and recorded, so that a later build can ask the same questions again and run Biber again only when an answer changed
 * (biberbuild.c). Files a client of `nutex serve` sends are read from its buffers (buffers.c), as every other input. */
#ifndef NUTEX_TEX_BIBERIO_H
#define NUTEX_TEX_BIBERIO_H

#include "nutex_biber.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BIO_EXISTS,      /* -e path */
    BIO_SIZE,        /* -s path (whether it is not empty) */
    BIO_READ,        /* the bytes of path */
    BIO_KPSEWHICH    /* the path kpsewhich gives for a name */
} BioKind;

typedef struct {
    BioKind kind;
    char *name;
    bool found;
    char *path;          /* BIO_KPSEWHICH: the path found */
    uint8_t *data;       /* BIO_READ: the bytes */
    size_t length;
} BioQuestion;

/* The indexes of the TeX tree that kpsewhich's answers come from, made when first needed and kept across runs. */
typedef struct BioTrees {
    struct TreeIndex *bib_tree;      /* the TeX tree's bibtex/bib */
    struct TreeIndex *tex_tree;      /* and its tex */
} BioTrees;

typedef struct BioRecord {
    BioQuestion *items;
    size_t count;
    size_t capacity;
    BioTrees *trees;                 /* the record owner's (not freed with the record) */
    char fetch_error[1024];          /* the first file of the TeX tree that could not be fetched (empty: none) */
} BioRecord;

/* The NbIo of a run whose questions and answers go to `record` (its `trees` set). The answers (bytes, paths) stay valid while the
 * record holds them, which is longer than the run. */
void bio_io(BioRecord *record, NbIo *io);
/* Forgets the questions. */
void bio_clear(BioRecord *record);
/* Frees the questions (the trees are the owner's: bio_trees_free). */
void bio_free(BioRecord *record);
void bio_trees_free(BioTrees *trees);
/* Whether every question of the record has the same answer now. */
bool bio_unchanged(BioRecord *record);

#endif
