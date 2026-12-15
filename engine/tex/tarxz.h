/* Reading a .tar.xz archive (tarxz.c): liblzma decompresses it, the tar members are handed to the caller one by one. Used by
 * texlive.c for the TeX Live package archives, whose bytes it has already checked against the catalogue's checksum. */
#ifndef NUTEX_TEX_TARXZ_H
#define NUTEX_TEX_TARXZ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef enum { TAR_FILE, TAR_DIRECTORY, TAR_SYMLINK, TAR_HARDLINK } TarKind;

typedef struct {
    const char *name;           /* as the archive has it (the ustar prefix, a GNU long name or a pax path applied) */
    TarKind kind;
    uint64_t size;              /* of a file's data */
    uint32_t mode;
    int64_t mtime;              /* seconds since the epoch */
    const char *link;           /* the target of a link, else "" */
} TarMember;

/* What the caller does with the members. `begin` is called for each member: it returns 1 and sets *fd to a descriptor open for
 * writing when the member's data is wanted (a file), 0 when it is skipped, -1 (with `why` set) to stop with an error. `end` is called
 * after the data of a wanted member was written to *fd (`ok`: all of it); it closes the descriptor and returns false (with `why`)
 * to stop with an error. */
typedef struct {
    int (*begin)(void *context, const TarMember *member, int *fd, char *why, size_t why_size);
    bool (*end)(void *context, const TarMember *member, int fd, bool ok, char *why, size_t why_size);
    void *context;
} TarSink;

/* Reads the archive at `path`: at most `max_output` bytes once decompressed. False with the reason in `why` (a corrupt archive, a
 * member of a kind other than a file, a directory or a link, a name longer than 4,096 bytes, more output than allowed, or what the
 * sink said). */
bool tarxz_read(const char *path, uint64_t max_output, const TarSink *sink, char *why, size_t why_size);

/* Decompresses the xz data at `data` into `out` (appended): at most `max_output` bytes. False with the reason in `why`. */
bool xz_decompress(const uint8_t *data, size_t length, uint64_t max_output, StrBuf *out, char *why, size_t why_size);

#endif
