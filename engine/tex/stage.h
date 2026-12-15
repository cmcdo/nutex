/* The files of the build in progress, before they reach the disk (stage.c).
 *
 * A build's outputs are one transaction: the files its passes write (the .aux, .toc, .bcf ... and the .bbl and .blg that BibTeX and
 * Biber make) and the files they remove are staged here, and reach the output directory only when the build ends well
 * (stage_commit). A build that fails leaves every file of the last good build as it was (stage_discard). Between the passes of one
 * build, every read of the build (ident.c disk_look for the FILE cells, BibTeX's and Biber's lookups, the comparisons that decide
 * on another pass) sees the directory as the build has made it so far: a staged file's bytes, a staged removal as a missing file,
 * the disk for the rest. Process state, like the client's buffers (buffers.h): one build at a time, so one table, empty between
 * builds. */
#ifndef NUTEX_TEX_STAGE_H
#define NUTEX_TEX_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    STAGE_FILES_MAX = 65536,        /* files one build stages (as many as the list of written files holds, session.c) */
};
#define STAGE_BYTES_MAX ((size_t)1 << 32)   /* bytes of all staged files of one build */

typedef enum {
    STAGE_NONE,                     /* the build has not staged the file: the disk's is the build's */
    STAGE_PRESENT,                  /* staged with these bytes */
    STAGE_REMOVED,                  /* staged as removed: the build does not see it (a file, or a directory a shell command removed) */
    STAGE_DIR                       /* a directory a shell command made (shell.c): no file there */
} StageState;

/* A staged file as it is now. `data` stays valid until the next change to the table. */
typedef struct {
    const uint8_t *data;
    size_t length;
    long mtime;                     /* seconds since the epoch: when it was staged, the date it would have on disk */
} StageView;

/* A build begins: the table is empty (said on stderr and emptied when it is not: a build that did not end). */
void stage_begin(void);
/* Whether a build is in progress (between stage_begin and stage_commit or stage_discard). */
bool stage_active(void);
/* Stages `path` with a copy of these bytes, in place of what was staged for it. False when the table is full (said on stderr): the
 * build is then broken (stage_broken). Outside a build, false and nothing staged. */
bool stage_put(const char *path, const uint8_t *data, size_t length);
/* Stages the removal of `path`. As stage_put for the limits. */
bool stage_remove(const char *path);
/* Stages a directory a shell command made, or removed (shell.c). As stage_put for the limits. Made outer ones first and removed inner
 * ones first when the build is committed, around the files. */
bool stage_mkdir(const char *path);
bool stage_rmdir(const char *path);
/* Calls `visit` for every staged path (its normal form, stage_key), in the order they were first staged. */
void stage_each(void (*visit)(void *context, const char *key, StageState state, const uint8_t *data, size_t length), void *context);
/* The normal form of `path` that the table keys files by (no empty part and no "." part, a leading "/" kept): two paths name the same
 * staged file when their forms are equal. A new string. */
char *stage_path_key(const char *path);
/* What the build has staged for `path`, and its bytes in *view when it is present. */
StageState stage_find(const char *path, StageView *view);
/* Whether the table could not hold what the build staged: the build cannot be committed. */
bool stage_broken(void);

/* The directory as the build sees it: the staged file, else the disk's. */
/* A fresh copy (one byte longer, for the reader) of the file at `path`; false when there is none or it cannot be read. */
bool stage_read(const char *path, uint8_t **data, size_t *length);
/* Whether the file at `path` exists. */
bool stage_exists(const char *path);
/* Whether the file at `path` holds exactly these bytes (false when it is missing). */
bool stage_holds(const char *path, const uint8_t *data, size_t length);

/* Writes every staged file and removes every staged removal, in the order they were first staged (the directories shell commands
 * made before them, those they removed after them), and empties the table. False when one could not be written or removed (said on
 * stderr; the others are done all the same). */
bool stage_commit(void);
/* Forgets everything staged: the disk stays as it was. */
void stage_discard(void);

#endif
