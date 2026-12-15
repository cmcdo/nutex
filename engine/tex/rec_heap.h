/* The recorder's heap (docs/tex-core-roadmap.md 5.86): the bodies of units and their arrays, kept apart from everything else.
 *
 * A cold build makes the bodies of every unit interleaved in time with the state they lead to (token lists, node lists, the
 * document's items). The freeze pass frees most of the bodies; in malloc's heap the long-lived blocks left between them hold their
 * pages, so the process stays at the size of the cold build. Here the bodies come from chunks of their own, one size class to a
 * chunk, and a chunk whose blocks are all freed is given back whole between builds.
 *
 * rheap_free and rheap_realloc take any pointer: one from malloc goes to free or realloc, so that an array made elsewhere (the
 * recorder's running arrays, the session loader's threads) may become a body's. Only the thread that called rheap_init uses the
 * chunks; on any other thread rheap_alloc is malloc. */
#ifndef NUTEX_TEX_REC_HEAP_H
#define NUTEX_TEX_REC_HEAP_H

#include <stdbool.h>
#include <stddef.h>

void rheap_init(void);
void *rheap_alloc(size_t bytes);
void *rheap_zalloc(size_t bytes);
void *rheap_realloc(void *p, size_t bytes);
void rheap_free(void *p);
/* Gives back the pages of the chunks that are empty, at most `max_chunks` of them; true when none is left. Between builds. */
bool rheap_give_back(size_t max_chunks);

typedef struct {
    size_t chunks_used;         /* chunks with at least one block */
    size_t chunks_empty;        /* empty chunks whose pages are still held */
    size_t chunks_given;        /* empty chunks given back */
    size_t bytes_used;          /* bytes of the blocks handed out (their size classes) */
} RheapStats;
RheapStats rheap_stats(void);

#endif
