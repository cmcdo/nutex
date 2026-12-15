/* Downloads from a TeX Live repository through libcurl (one of the libraries NuTeX links, AGENTS.md).
 *
 * Only https:// (and, for a repository on this machine, file://) URLs are read; a redirect may only lead to another https:// URL.
 * Every download has a size limit given by its caller (the catalogue says how long each archive is), a connection timeout, a
 * minimum speed and a total timeout that grows with the size, and at most FETCH_CONCURRENCY run at once, on at most
 * FETCH_CONNECTIONS connections of one multi handle (which keeps them open between calls; over HTTP/2 the downloads share them as
 * streams). Each download is told to the caller as it ends, so that unpacking it overlaps the others. The first download fixes the mirror: mirror.ctan.org redirects each request
 * to a nearby mirror, possibly another each time, and two mirrors need not be in step, so every later request goes to the one the
 * first was sent to. */
#define _POSIX_C_SOURCE 200809L
#include "fetch.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    CONNECT_TIMEOUT_S = 30,
    LOW_SPEED_BYTES_PER_S = 1024,       /* slower than this ... */
    LOW_SPEED_TIME_S = 60,              /* ... for this long ends a download */
    BASE_TIMEOUT_S = 120,               /* the total timeout of a download: this, and a second for each MIN_RATE bytes */
    MIN_RATE_BYTES_PER_S = 32 * 1024,
    MAX_REDIRECTS = 5,
    POLL_TIMEOUT_MS = 1000,             /* the longest wait for a socket (a wait ends as soon as one is ready) */
    URL_MAX = 4096
};

struct Fetcher {
    char base[URL_MAX];         /* the repository, without a slash at the end */
    bool https;                 /* else file:// */
    bool offline;
    bool pinned;                /* the base is the mirror the first download went to */
    CURLM *multi;               /* NULL after fetch_quiet, until the next fetch_run makes another */
};

/* What a running download writes into. */
typedef struct {
    FetchJob *job;
    FILE *file;
    Sha512 hash;
    bool too_long;
    char error[CURL_ERROR_SIZE];
    char url[URL_MAX];
} Transfer;

static bool curl_started = false;

/* Ends a multi handle: its connections close, and the threads of its resolver are joined (libcurl keeps a pool of them, which ends
 * a while after its last lookup). */
static void multi_end(CURLM *multi) {
    CURLMcode done = curl_multi_cleanup(multi);
    if (done != CURLM_OK) {
        /* (nothing is left to do with the handle; what it held is gone with the process) */
        fprintf(stderr, "NuTeX: libcurl: %s\n", curl_multi_strerror(done));
    }
}

/* A multi handle that multiplexes its downloads over at most FETCH_CONNECTIONS connections; NULL with the reason in `why`. */
static CURLM *multi_new(char *why, size_t why_size) {
    CURLM *multi = curl_multi_init();
    if (multi == NULL) {
        snprintf(why, why_size, "libcurl cannot make a multi handle");
        return NULL;
    }
    CURLMcode set = curl_multi_setopt(multi, CURLMOPT_PIPELINING, (long)CURLPIPE_MULTIPLEX);
    if (set != CURLM_OK) {
        snprintf(why, why_size, "libcurl: %s", curl_multi_strerror(set));
        multi_end(multi);
        return NULL;
    }
    set = curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)FETCH_CONNECTIONS);
    if (set != CURLM_OK) {
        snprintf(why, why_size, "libcurl: %s", curl_multi_strerror(set));
        multi_end(multi);
        return NULL;
    }
    return multi;
}

Fetcher *fetch_open(const char *url, bool offline, char *why, size_t why_size) {
    bool https = strncmp(url, "https://", 8) == 0;
    bool file = strncmp(url, "file://", 7) == 0;
    if (!https && !file) {
        snprintf(why, why_size, "the repository %s is neither https:// nor file:// (NuTeX fetches over HTTPS only)", url);
        return NULL;
    }
    size_t length = strlen(url);
    while (length > 0 && url[length - 1] == '/') {
        length -= 1;
    }
    if (length + 1 > URL_MAX) {
        snprintf(why, why_size, "the repository URL is longer than %d bytes", URL_MAX - 1);
        return NULL;
    }
    if (!curl_started) {
        CURLcode started = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (started != CURLE_OK) {
            snprintf(why, why_size, "libcurl cannot start: %s", curl_easy_strerror(started));
            return NULL;
        }
        curl_started = true;
    }
    Fetcher *f = xcalloc(1, sizeof *f);
    memcpy(f->base, url, length);
    f->base[length] = 0;
    f->https = https;
    f->offline = offline;
    f->multi = multi_new(why, why_size);
    if (f->multi == NULL) {
        free(f);
        return NULL;
    }
    return f;
}

void fetch_close(Fetcher *f) {
    if (f == NULL) {
        return;
    }
    fetch_quiet(f);
    free(f);
}

void fetch_quiet(Fetcher *f) {
    if (f == NULL || f->multi == NULL) {
        return;
    }
    multi_end(f->multi);
    f->multi = NULL;
}

const char *fetch_base(const Fetcher *f) {
    return f->base;
}

static size_t write_bytes(char *data, size_t size, size_t count, void *context) {
    Transfer *t = context;
    size_t n = size * count;
    if (t->job->bytes + n > t->job->max_bytes) {
        t->too_long = true;
        return 0;                       /* (libcurl ends the download with CURLE_WRITE_ERROR) */
    }
    if (t->file != NULL) {
        if (fwrite(data, 1, n, t->file) != n) {
            snprintf(t->job->why, sizeof t->job->why, "writing %s: %s", t->job->path, strerror(errno));
            return 0;
        }
    } else {
        strbuf_append_bytes(&t->job->memory, data, n);
    }
    sha512_update(&t->hash, data, n);
    t->job->bytes += n;
    return n;
}

#define SET(option, value)                                                                                                   \
    do {                                                                                                                     \
        CURLcode code_ = curl_easy_setopt(easy, option, value);                                                             \
        if (code_ != CURLE_OK) {                                                                                             \
            snprintf(job->why, sizeof job->why, "libcurl: setting %s: %s", #option, curl_easy_strerror(code_));             \
            curl_easy_cleanup(easy);                                                                                         \
            return NULL;                                                                                                     \
        }                                                                                                                    \
    } while (0)

/* An easy handle for `job`, writing into `t` (whose file is open, when the job has one). NULL with job->why set. */
static CURL *start_transfer(Fetcher *f, FetchJob *job, Transfer *t) {
    CURL *easy = curl_easy_init();
    if (easy == NULL) {
        snprintf(job->why, sizeof job->why, "libcurl cannot make a handle");
        return NULL;
    }
    int written = snprintf(t->url, sizeof t->url, "%s/%s", f->base, job->relative);
    if (written < 0 || (size_t)written >= sizeof t->url) {
        snprintf(job->why, sizeof job->why, "the URL of %s is too long", job->relative);
        curl_easy_cleanup(easy);
        return NULL;
    }
    long timeout_s = BASE_TIMEOUT_S + (long)(job->max_bytes / MIN_RATE_BYTES_PER_S);
    const char *protocols = "file";
    if (f->https) {
        protocols = "https";
    }
    SET(CURLOPT_URL, t->url);
    SET(CURLOPT_PROTOCOLS_STR, protocols);
    SET(CURLOPT_REDIR_PROTOCOLS_STR, "https");
    SET(CURLOPT_FOLLOWLOCATION, 1L);
    SET(CURLOPT_MAXREDIRS, (long)MAX_REDIRECTS);
    SET(CURLOPT_CONNECTTIMEOUT, (long)CONNECT_TIMEOUT_S);
    SET(CURLOPT_LOW_SPEED_LIMIT, (long)LOW_SPEED_BYTES_PER_S);
    SET(CURLOPT_LOW_SPEED_TIME, (long)LOW_SPEED_TIME_S);
    SET(CURLOPT_TIMEOUT, timeout_s);
    SET(CURLOPT_FAILONERROR, 1L);
    SET(CURLOPT_NOSIGNAL, 1L);
    SET(CURLOPT_USERAGENT, "NuTeX");
    SET(CURLOPT_WRITEFUNCTION, write_bytes);
    SET(CURLOPT_WRITEDATA, t);
    SET(CURLOPT_ERRORBUFFER, t->error);
    SET(CURLOPT_PRIVATE, t);
    SET(CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)job->max_bytes);
    return easy;
}

#undef SET

/* The mirror a redirect led the download of `relative` to: the effective URL without "/relative" at its end. */
static void pin_base(Fetcher *f, CURL *easy, const char *relative) {
    f->pinned = true;
    char *effective = NULL;
    if (curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK || effective == NULL) {
        return;                         /* (the base stays as given: every request is then redirected on its own) */
    }
    size_t length = strlen(effective);
    size_t tail = strlen(relative) + 1;
    if (length <= tail || length - tail + 1 > sizeof f->base) {
        return;
    }
    if (effective[length - tail] != '/' || strcmp(effective + length - tail + 1, relative) != 0) {
        return;
    }
    if (strncmp(effective, "https://", 8) != 0) {
        return;
    }
    memcpy(f->base, effective, length - tail);
    f->base[length - tail] = 0;
}

/* The end of the download of `job`: its verdict from libcurl's result and what was received. */
static void finish_transfer(Fetcher *f, Transfer *t, CURL *easy, CURLcode result) {
    FetchJob *job = t->job;
    if (t->file != NULL) {
        if (fclose(t->file) != 0 && result == CURLE_OK) {
            snprintf(job->why, sizeof job->why, "writing %s: %s", job->path, strerror(errno));
            result = CURLE_WRITE_ERROR;
        }
        t->file = NULL;
    }
    if (t->too_long || result == CURLE_FILESIZE_EXCEEDED) {
        snprintf(job->why, sizeof job->why, "%.300s is longer than the %llu bytes expected", t->url, (unsigned long long)job->max_bytes);
        job->wrong_size = true;
    } else if (result != CURLE_OK) {
        if (job->why[0] == 0) {
            const char *detail = t->error;
            if (detail[0] == 0) {
                detail = curl_easy_strerror(result);
            }
            snprintf(job->why, sizeof job->why, "network error fetching %.300s: %.150s", t->url, detail);
        }
    } else {
        long status = 0;
        CURLcode got = curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
        if (got != CURLE_OK) {
            snprintf(job->why, sizeof job->why, "libcurl: %s", curl_easy_strerror(got));
        } else if (f->https && status != 200) {
            snprintf(job->why, sizeof job->why, "fetching %.300s: HTTP status %ld", t->url, status);
        } else if (job->exact && job->bytes != job->max_bytes) {
            snprintf(job->why, sizeof job->why, "%.300s is %llu bytes long, not the %llu bytes expected", t->url,
                     (unsigned long long)job->bytes, (unsigned long long)job->max_bytes);
            job->wrong_size = true;
        } else {
            job->ok = true;
            if (f->https && !f->pinned) {
                pin_base(f, easy, job->relative);
            }
        }
    }
    uint8_t digest[SHA512_DIGEST_BYTES];
    sha512_final(&t->hash, digest);
    sha512_digest_hex(digest, job->sha512);
    if (!job->ok && job->path != NULL) {
        if (unlink(job->path) != 0 && errno != ENOENT) {
            /* (the caller's staging directory is removed as a whole after a failure) */
        }
    }
}

/* What a call of fetch_run tells its caller: each job as it ends. */
typedef struct {
    FetchDone done;
    void *context;
} Completion;

static void complete(const Completion *c, FetchJob *job) {
    if (c->done != NULL) {
        c->done(c->context, job);
    }
}

/* Ends a job that never started: its file (made already) goes. */
static void abandon(Transfer *t) {
    if (t->file == NULL) {
        return;
    }
    if (fclose(t->file) != 0) {
        /* (the job has failed already; the file is removed below) */
    }
    t->file = NULL;
    if (unlink(t->job->path) != 0) {
        /* (the caller's staging directory is removed as a whole after a failure) */
    }
}

/* Runs jobs[0, count): at most FETCH_CONCURRENCY at once, each told to `c` as it ends. */
static void run_some(Fetcher *f, FetchJob *jobs, size_t count, const Completion *c) {
    Transfer *transfers = xcalloc(count, sizeof *transfers);
    CURL **handles = xcalloc(count, sizeof *handles);
    size_t next = 0;
    size_t running = 0;
    for (;;) {
        while (next < count && running < FETCH_CONCURRENCY) {
            FetchJob *job = &jobs[next];
            Transfer *t = &transfers[next];
            t->job = job;
            sha512_init(&t->hash);
            next += 1;
            if (job->path != NULL) {
                t->file = fopen(job->path, "wbx");
                if (t->file == NULL) {
                    snprintf(job->why, sizeof job->why, "cannot create %s: %s", job->path, strerror(errno));
                    complete(c, job);
                    continue;
                }
            }
            CURL *easy = start_transfer(f, job, t);
            if (easy == NULL) {
                abandon(t);
                complete(c, job);
                continue;
            }
            CURLMcode added = curl_multi_add_handle(f->multi, easy);
            if (added != CURLM_OK) {
                snprintf(job->why, sizeof job->why, "libcurl: %s", curl_multi_strerror(added));
                curl_easy_cleanup(easy);
                abandon(t);
                complete(c, job);
                continue;
            }
            handles[next - 1] = easy;
            running += 1;
        }
        if (running == 0) {
            break;
        }
        /* Waits for the sockets only while no download has ended: polling after one ended (the last one, say) would wait out the
         * whole timeout, a second added to every download made alone. */
        int still = 0;
        CURLMcode performed = curl_multi_perform(f->multi, &still);
        if (performed == CURLM_OK && still > 0 && (size_t)still == running) {
            performed = curl_multi_poll(f->multi, NULL, 0, POLL_TIMEOUT_MS, NULL);
        }
        if (performed != CURLM_OK) {
            /* the multi handle itself failed: every running download fails with it */
            for (size_t i = 0; i < next; ++i) {
                if (handles[i] == NULL) {
                    continue;
                }
                snprintf(jobs[i].why, sizeof jobs[i].why, "libcurl: %s", curl_multi_strerror(performed));
                finish_transfer(f, &transfers[i], handles[i], CURLE_ABORTED_BY_CALLBACK);
                jobs[i].ok = false;
                curl_multi_remove_handle(f->multi, handles[i]);
                curl_easy_cleanup(handles[i]);
                handles[i] = NULL;
                complete(c, &jobs[i]);
            }
            running = 0;
            continue;
        }
        for (;;) {
            int queued = 0;
            CURLMsg *message = curl_multi_info_read(f->multi, &queued);
            if (message == NULL) {
                break;
            }
            if (message->msg != CURLMSG_DONE) {
                continue;
            }
            CURL *easy = message->easy_handle;
            CURLcode result = message->data.result;
            char *private_data = NULL;
            if (curl_easy_getinfo(easy, CURLINFO_PRIVATE, &private_data) != CURLE_OK || private_data == NULL) {
                continue;                   /* (cannot happen: every handle carries its transfer) */
            }
            Transfer *t = (Transfer *)(void *)private_data;
            finish_transfer(f, t, easy, result);
            size_t index = (size_t)(t - transfers);
            curl_multi_remove_handle(f->multi, easy);
            curl_easy_cleanup(easy);
            handles[index] = NULL;
            running -= 1;
            complete(c, t->job);
        }
    }
    free(handles);
    free(transfers);
}

bool fetch_run(Fetcher *f, FetchJob *jobs, size_t count, FetchDone done, void *context) {
    Completion c;
    c.done = done;
    c.context = context;
    for (size_t i = 0; i < count; ++i) {
        jobs[i].ok = false;
        jobs[i].why[0] = 0;
        jobs[i].bytes = 0;
        jobs[i].sha512[0] = 0;
    }
    if (f->https && f->offline) {
        for (size_t i = 0; i < count; ++i) {
            snprintf(jobs[i].why, sizeof jobs[i].why, "offline: %.250s/%.150s is not fetched (NUTEX_OFFLINE is set)", f->base, jobs[i].relative);
            complete(&c, &jobs[i]);
        }
        return false;
    }
    if (f->multi == NULL) {
        char why[256];
        f->multi = multi_new(why, sizeof why);
        if (f->multi == NULL) {
            for (size_t i = 0; i < count; ++i) {
                snprintf(jobs[i].why, sizeof jobs[i].why, "%s", why);
                complete(&c, &jobs[i]);
            }
            return false;
        }
    }
    size_t first = 0;
    if (f->https && !f->pinned && count > 0) {
        run_some(f, jobs, 1, &c);       /* the first download alone, which fixes the mirror the others go to */
        first = 1;
    }
    if (count > first) {
        run_some(f, jobs + first, count - first, &c);
    }
    bool all = true;
    for (size_t i = 0; i < count; ++i) {
        if (!jobs[i].ok) {
            all = false;
        }
    }
    return all;
}

bool fetch_get(Fetcher *f, const char *relative, uint64_t max_bytes, StrBuf *out, char *why, size_t why_size) {
    FetchJob job;
    memset(&job, 0, sizeof job);
    job.relative = relative;
    job.max_bytes = max_bytes;
    bool ok = fetch_run(f, &job, 1, NULL, NULL);
    if (!ok) {
        snprintf(why, why_size, "%s", job.why);
        strbuf_free(&job.memory);
        return false;
    }
    *out = job.memory;
    return true;
}
