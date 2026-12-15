/* The client's buffers (docs/nutex.md, "Sending the text instead of saving it"; docs/tex-core-roadmap.md 5.82): files of the
 * document directory whose bytes a `nutex serve` client sent with `put` and changed with `edit`. While a file is buffered, every read of it by
 * the engine (the main file, \input, \openin, \pdffilesize, an image, a .bib) gets the buffer's bytes and date instead of the disk's;
 * `drop` sends it back to the disk. Nothing is ever written to a buffer by a build. Process state: one table for the process, changed only
 * between builds by the request loop. */
#ifndef NUTEX_TEX_BUFFERS_H
#define NUTEX_TEX_BUFFERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    BUFFER_FILES_MAX = 1024,        /* files buffered at once */
    BUFFER_NAME_MAX = 200,          /* bytes of a name (a request line is at most 255 bytes) */
};
#define BUFFER_FILE_MAX ((size_t)64 << 20)      /* bytes of one file, and of the payload of one request */
#define BUFFER_TOTAL_MAX ((size_t)512 << 20)    /* bytes of all buffered files together */

/* A buffered file as it is now. `version` names these bytes for the life of the process: two views with the same version have the same
 * bytes (versions are never reused). `data` stays valid until the next request changes the table. */
typedef struct {
    const uint8_t *data;
    size_t length;
    long mtime;                     /* seconds since the epoch: what \pdffilemoddate and the FILE cells see */
    uint64_t version;
} BufferView;

/* Whether `path` (a name as the engine looks it up: relative to the working directory, or absolute) is buffered; fills *view if so. */
bool buffer_find(const char *path, BufferView *view);
/* Calls `visit` for every buffered file, with its canonical name (relative to the working directory), in no particular order. */
void buffer_each(void (*visit)(void *context, const char *name, const BufferView *view), void *context);
/* A fresh copy (one byte longer, for the reader) of buffered file `path` and its version; false when it is not buffered. */
bool buffer_copy(const char *path, uint8_t **data, size_t *length, uint64_t *version);
/* What changed in buffered file `path` since version `base`: true when it is known, and then the first *lo bytes and the last *tail
 * bytes of the file now are those of version `base` (each is at most the length of either; the two may overlap). False when it is not known: the
 * file is not buffered, or `base` is not the version the table counts from (buffer_settled). */
bool buffer_changes_since(const char *path, uint64_t base, size_t *lo, size_t *tail);
/* A build kept version `version` of `path`: changes are counted from it from now on. Nothing when the file is not buffered or has
 * another version now. */
void buffer_settled(const char *path, uint64_t version);

/* The canonical name of `path` in out[BUFFER_NAME_MAX + 1]: relative to the working directory, its empty and "." parts left out. False
 * when it has none: a ".." part, an absolute path outside the working directory, nothing left, or longer than any buffered name. */
bool buffer_canonical(const char *path, char *out);
/* Whether a `nutex serve` request line is one of `put`, `edit`, `drop`. */
bool buffer_request_is(const char *line);
/* Answers one such request (`line` as fgets read it, with its \n when it fits), reading its payload from `in` and writing one answer line
 * to `out`. `written(context, name)` says whether the build writes the file `name` (canonical, relative): such a name is refused.
 * False when the input ended inside the request (the server ends as on end of input). */
bool buffer_request(const char *line, FILE *in, FILE *out, bool (*written)(void *context, const char *name), void *context);
/* Frees every buffer (end of the process). */
void buffers_free(void);

#endif
