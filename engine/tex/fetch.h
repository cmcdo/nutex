/* Downloads from a TeX Live repository (fetch.c): HTTPS through libcurl, or a local file:// repository. Used by texlive.c only. */
#ifndef NUTEX_TEX_FETCH_H
#define NUTEX_TEX_FETCH_H

#include "sha512.h"
#include "util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Fetcher Fetcher;

/* One download: the file `relative` under the repository, at most `max_bytes` long, into memory (`path` NULL: `memory`) or into the
 * new file `path`. When `exact` is set the download must be exactly `max_bytes` long. After fetch_run: `ok`, else `why`; `bytes`
 * received and the SHA-512 of them. */
typedef struct {
    const char *relative;
    const char *path;
    uint64_t max_bytes;
    bool exact;
    StrBuf memory;
    bool ok;
    bool wrong_size;            /* (set by fetch_run) the file was longer than max_bytes, or not exactly as long when `exact` */
    char why[512];
    uint64_t bytes;
    char sha512[SHA512_HEX_BYTES];
} FetchJob;

/* A fetcher for the repository at `url` (https://... or file://...; anything else is refused). With `offline` nothing but a file://
 * repository is read. NULL with the reason in `why` when the URL is refused or libcurl cannot start. */
Fetcher *fetch_open(const char *url, bool offline, char *why, size_t why_size);
void fetch_close(Fetcher *f);
/* Lets go of libcurl's handle, its connections and the threads of its resolver, keeping the mirror the downloads go to; the next
 * fetch_run makes another handle. Before a fork (solo.c), which must find no thread but the caller's. */
void fetch_quiet(Fetcher *f);
/* The repository's URL as it is used now: after the first download, the mirror a redirect led to (mirror.ctan.org sends each
 * request to a nearby mirror; the first one is kept for the rest of the process, so that every file comes from one mirror). */
const char *fetch_base(const Fetcher *f);
/* Told of each job of fetch_run as it ends (ok or not) while the others go on, so that what is done with its bytes overlaps the
 * downloads still running. */
typedef void (*FetchDone)(void *context, FetchJob *job);
/* Runs `count` downloads, at most FETCH_CONCURRENCY at once, calling `done` (unless NULL) for each as it ends. True when all
 * succeeded. */
bool fetch_run(Fetcher *f, FetchJob *jobs, size_t count, FetchDone done, void *context);
/* fetch_run for one job into memory. */
bool fetch_get(Fetcher *f, const char *relative, uint64_t max_bytes, StrBuf *out, char *why, size_t why_size);

#define FETCH_CONCURRENCY 16         /* downloads at once: over HTTP/2 they share the connections, as streams */
#define FETCH_CONNECTIONS 4          /* connections to the mirror at once */

#endif
