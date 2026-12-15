/* The far store (store.h, docs/tex-core-roadmap.md 5.87). */
#define _GNU_SOURCE             /* (O_TMPFILE) */
#include "store.h"
#include "codec.h"
#include "xalloc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The files the store reads: at most this many (the own file, the one being compacted into, and loaded sessions' far sections). */
enum { STORE_FILES_MAX = 16 };
/* Compaction is worth it only once this many bytes of the own file are dead. */
#define STORE_COMPACT_MIN ((uint64_t)32 << 20)
/* The own file is never made longer than this (a document of 100,000 pages keeps about 2 GB of page operations far). */
#define STORE_FILE_MAX ((uint64_t)1 << 36)

typedef struct {
    int fd;                     /* -1: the slot is free */
    char *path;                 /* for messages */
    uint64_t base, length;      /* the bytes [base, base + length) of the file are the store's */
    uint64_t live;              /* bytes of records still referred to (headers included) */
    uint64_t dead;
    bool own;                   /* the process's own file: appended to */
} StoreFile;

static struct {
    StoreFile files[STORE_FILES_MAX];
    bool init;
    char *dir;
    uint16_t own;               /* the own file's number (0: none yet) */
    uint16_t old_own;           /* during compaction: the file records are moved from */
    bool broken;
    bool held;                  /* (store_hold) a loaded file nothing refers to stays open */
    uint64_t epoch;             /* rises whenever a file is closed or another becomes the own one: references made before may not fit */
    bool put_failed;            /* (said once) */
    uint64_t puts, gets;
    StoreRef last_put;          /* (fault farstale) */
} g;

static void store_init(void) {
    if (g.init) {
        return;
    }
    for (int i = 0; i < STORE_FILES_MAX; ++i) {
        g.files[i].fd = -1;
    }
    g.init = true;
}

bool store_fault(const char *name) {
    const char *e = getenv("NUTEX_FAULT");
    if (e == NULL) {
        return false;
    }
    return strstr(e, name) != NULL;
}

void store_set_dir(const char *dir) {
    store_init();
    free(g.dir);
    g.dir = NULL;
    if (dir != NULL) {
        g.dir = xstrdup(dir);
    }
}

uint64_t store_sum(const uint8_t *data, size_t length) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)length;
    size_t i = 0;
    while (i + 8 <= length) {
        uint64_t x = 0;
        memcpy(&x, data + i, sizeof x);
        h = (h ^ x) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
        i += 8;
    }
    while (i < length) {
        h = (h ^ data[i]) * 0x100000001b3ull;
        i += 1;
    }
    h ^= h >> 29;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 32;
    return h;
}

static int free_slot(void) {
    for (int i = 0; i < STORE_FILES_MAX; ++i) {
        if (g.files[i].fd < 0) {
            return i;
        }
    }
    return -1;
}

int store_unlinked_file(const char *what, char **path_out) {
    const char *dir = g.dir;
    if (dir == NULL) {
        dir = getenv("TMPDIR");
    }
    if (dir == NULL || *dir == 0) {
        dir = "/tmp";
    }
    size_t n = strlen(dir) + strlen(what) + 32;
    char *path = xmalloc(n);
    int fd = -1;
#ifdef O_TMPFILE
    fd = open(dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) {
        snprintf(path, n, "%s/(%s)", dir, what);
        *path_out = path;
        return fd;
    }
#endif
    snprintf(path, n, "%s/nutex-XXXXXX", dir);
    fd = mkstemp(path);
    if (fd < 0) {
        fprintf(stderr, "NuTeX: cannot make the %s in %s: %s\n", what, dir, strerror(errno));
        free(path);
        return -1;
    }
    if (unlink(path) != 0) {
        fprintf(stderr, "NuTeX: cannot unlink the %s %s: %s\n", what, path, strerror(errno));
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        fprintf(stderr, "NuTeX: the %s %s: %s\n", what, path, strerror(errno));
    }
    *path_out = path;
    return fd;
}

static uint16_t own_file_make(void) {
    int slot = free_slot();
    if (slot < 0) {
        fprintf(stderr, "NuTeX: the far store has no room for another file\n");
        return 0;
    }
    char *path = NULL;
    int fd = store_unlinked_file("far store", &path);
    if (fd < 0) {
        return 0;
    }
    StoreFile *f = &g.files[slot];
    memset(f, 0, sizeof *f);
    f->fd = fd;
    f->path = path;
    f->own = true;
    return (uint16_t)(slot + 1);
}

static bool write_all(int fd, const uint8_t *p, size_t n, uint64_t at) {
    while (n > 0) {
        ssize_t got = pwrite(fd, p, n, (off_t)at);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (got == 0) {
            errno = EIO;
            return false;
        }
        p += got;
        n -= (size_t)got;
        at += (uint64_t)got;
    }
    return true;
}

static bool read_all(int fd, uint8_t *p, size_t n, uint64_t at) {
    while (n > 0) {
        ssize_t got = pread(fd, p, n, (off_t)at);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (got == 0) {
            errno = 0;
            return false;
        }
        p += got;
        n -= (size_t)got;
        at += (uint64_t)got;
    }
    return true;
}

/* Appends header and payload to file `num` (one of the own files); false when it cannot. */
static bool append_record(uint16_t num, const uint8_t *data, size_t length, uint64_t sum, StoreRef *ref) {
    StoreFile *f = &g.files[num - 1];
    if (f->length + STORE_HEADER_BYTES + length > STORE_FILE_MAX) {
        errno = EFBIG;
        return false;
    }
    uint8_t *buf = xmalloc(STORE_HEADER_BYTES + length);
    memcpy(buf, "NUFR", 4);
    put_u32le(buf + 4, (uint32_t)length);
    put_u64le(buf + 8, sum);
    memcpy(buf + STORE_HEADER_BYTES, data, length);
    if (store_fault("farcorrupt") && g.puts > 0 && length > 0) {
        buf[STORE_HEADER_BYTES + length / 2] ^= 0x20;     /* fault: the record is damaged on disk */
    }
    bool ok = write_all(f->fd, buf, STORE_HEADER_BYTES + length, f->length);
    free(buf);
    if (!ok) {
        return false;
    }
    ref->file = num;
    ref->off = f->length;
    ref->len = (uint32_t)length;
    ref->sum = sum;
    f->length += STORE_HEADER_BYTES + length;
    f->live += STORE_HEADER_BYTES + length;
    return true;
}

bool store_put(const uint8_t *data, size_t length, StoreRef *ref) {
    store_init();
    memset(ref, 0, sizeof *ref);
    if (g.broken || length > STORE_RECORD_MAX) {
        return false;
    }
    if (g.own == 0) {
        g.own = own_file_make();
        if (g.own == 0) {
            if (!g.put_failed) {
                fprintf(stderr, "NuTeX: far pages stay in memory (no store file)\n");
                g.put_failed = true;
            }
            return false;
        }
    }
    uint64_t sum = store_sum(data, length);
    if (!append_record(g.own, data, length, sum, ref)) {
        if (!g.put_failed) {
            fprintf(stderr, "NuTeX: writing the far store %s: %s; far pages stay in memory\n", g.files[g.own - 1].path,
                    strerror(errno));
            g.put_failed = true;
        }
        return false;
    }
    StoreRef written = *ref;
    if (store_fault("farstale") && g.last_put.file == ref->file) {
        *ref = g.last_put;                  /* fault: the reference is to the record written before (a stale record, intact) */
        g.files[ref->file - 1].live += STORE_HEADER_BYTES + ref->len;
    }
    g.last_put = written;
    g.puts += 1;
    return true;
}

/* Says why a read failed: the file, the record's offset and what was wrong. */
static void say(char *why, size_t cap, const char *path, uint64_t off, const char *detail) {
    if (why == NULL || cap == 0) {
        return;
    }
    snprintf(why, cap, "%s: the record at %llu %s", path, (unsigned long long)off, detail);
}

uint8_t *store_get(const StoreRef *ref, char *why, size_t why_cap) {
    store_init();
    if (ref->file == 0 || ref->file > STORE_FILES_MAX || g.files[ref->file - 1].fd < 0) {
        say(why, why_cap, "(the far store)", ref->off, "is in no file the store has open");
        g.broken = true;
        return NULL;
    }
    StoreFile *f = &g.files[ref->file - 1];
    if (!store_ref_fits(ref)) {
        say(why, why_cap, f->path, ref->off, "lies outside the file");
        g.broken = true;
        return NULL;
    }
    uint8_t header[STORE_HEADER_BYTES];
    if (!read_all(f->fd, header, sizeof header, f->base + ref->off)) {
        say(why, why_cap, f->path, ref->off, "cannot be read");
        g.broken = true;
        return NULL;
    }
    if (memcmp(header, "NUFR", 4) != 0 || get_u32le(header + 4) != ref->len || get_u64le(header + 8) != ref->sum) {
        say(why, why_cap, f->path, ref->off, "is not the one referred to");
        g.broken = true;
        return NULL;
    }
    uint8_t *data = xmalloc((size_t)ref->len + 1);
    if (!read_all(f->fd, data, ref->len, f->base + ref->off + STORE_HEADER_BYTES)) {
        say(why, why_cap, f->path, ref->off, "cannot be read");
        free(data);
        g.broken = true;
        return NULL;
    }
    if (store_sum(data, ref->len) != ref->sum) {
        say(why, why_cap, f->path, ref->off, "is damaged (its checksum)");
        free(data);
        g.broken = true;
        return NULL;
    }
    g.gets += 1;
    return data;
}

bool store_ref_fits(const StoreRef *ref) {
    if (ref->file == 0 || ref->file > STORE_FILES_MAX) {
        return false;
    }
    const StoreFile *f = &g.files[ref->file - 1];
    if (f->fd < 0 || ref->len > STORE_RECORD_MAX) {
        return false;
    }
    uint64_t end = ref->off + STORE_HEADER_BYTES + (uint64_t)ref->len;
    return ref->off < f->length && end <= f->length;
}

static void file_close(StoreFile *f) {
    g.epoch += 1;
    if (f->fd >= 0 && close(f->fd) != 0) {
        fprintf(stderr, "NuTeX: closing the far store %s: %s\n", f->path, strerror(errno));
    }
    free(f->path);
    memset(f, 0, sizeof *f);
    f->fd = -1;
}

void store_forget(const StoreRef *ref) {
    if (ref->file == 0 || ref->file > STORE_FILES_MAX) {
        return;
    }
    StoreFile *f = &g.files[ref->file - 1];
    if (f->fd < 0) {
        return;
    }
    uint64_t bytes = STORE_HEADER_BYTES + (uint64_t)ref->len;
    if (f->live >= bytes) {
        f->live -= bytes;
    } else {
        f->live = 0;
    }
    f->dead += bytes;
    if (!f->own && f->live == 0 && !g.held) {
        file_close(f);                  /* (a loaded session's far section nothing refers to any more) */
    }
}

bool store_copy_out(const StoreRef *ref, int fd, uint64_t base, uint64_t *at) {
    char why[256];
    uint8_t *data = store_get(ref, why, sizeof why);
    if (data == NULL) {
        return false;
    }
    uint8_t header[STORE_HEADER_BYTES];
    memcpy(header, "NUFR", 4);
    put_u32le(header + 4, ref->len);
    put_u64le(header + 8, ref->sum);
    bool ok = write_all(fd, header, sizeof header, base + *at) && write_all(fd, data, ref->len, base + *at + STORE_HEADER_BYTES);
    free(data);
    if (ok) {
        *at += STORE_HEADER_BYTES + (uint64_t)ref->len;
    }
    return ok;
}

uint16_t store_attach(int fd, const char *path, uint64_t base, uint64_t length) {
    store_init();
    int slot = free_slot();
    if (slot < 0) {
        fprintf(stderr, "NuTeX: the far store has no room for the session %s\n", path);
        if (close(fd) != 0) {
            fprintf(stderr, "NuTeX: closing %s: %s\n", path, strerror(errno));
        }
        return 0;
    }
    StoreFile *f = &g.files[slot];
    memset(f, 0, sizeof *f);
    f->fd = fd;
    f->path = xstrdup(path);
    f->base = base;
    f->length = length;
    f->own = false;
    return (uint16_t)(slot + 1);
}

void store_live(const StoreRef *ref) {
    if (ref->file == 0 || ref->file > STORE_FILES_MAX) {
        return;
    }
    StoreFile *f = &g.files[ref->file - 1];
    uint64_t bytes = STORE_HEADER_BYTES + (uint64_t)ref->len;
    f->live += bytes;
    if (f->dead >= bytes) {
        f->dead -= bytes;               /* (a record forgotten by the state a repack let go of, referred to by the state it loaded) */
    }
}

void store_hold(bool on) {
    g.held = on;
    if (on) {
        return;
    }
    for (int i = 0; i < STORE_FILES_MAX; ++i) {
        StoreFile *f = &g.files[i];
        if (f->fd >= 0 && !f->own && f->live == 0) {
            file_close(f);
        }
    }
}

uint64_t store_epoch(void) {
    return g.epoch;
}

void store_refuse(void) {
    g.broken = true;
}

void store_detach(uint16_t file) {
    if (file == 0 || file > STORE_FILES_MAX) {
        return;
    }
    StoreFile *f = &g.files[file - 1];
    if (f->fd >= 0 && !f->own) {
        file_close(f);
    }
}

bool store_broken(void) {
    return g.broken;
}

void store_reset(void) {
    store_init();
    for (int i = 0; i < STORE_FILES_MAX; ++i) {
        if (g.files[i].fd >= 0) {
            file_close(&g.files[i]);
        }
    }
    g.own = 0;
    g.old_own = 0;
    g.epoch += 1;
    g.broken = false;
    g.held = false;
    g.put_failed = false;
    memset(&g.last_put, 0, sizeof g.last_put);
}

bool store_wants_compaction(void) {
    if (g.own == 0 || g.old_own != 0 || g.broken) {
        return false;
    }
    const StoreFile *f = &g.files[g.own - 1];
    return f->dead > f->live && f->dead > STORE_COMPACT_MIN;
}

bool store_compaction_begin(void) {
    if (g.own == 0 || g.old_own != 0) {
        return false;
    }
    uint16_t fresh = own_file_make();
    if (fresh == 0) {
        return false;
    }
    g.old_own = g.own;
    g.own = fresh;
    g.epoch += 1;
    memset(&g.last_put, 0, sizeof g.last_put);
    return true;
}

bool store_move(StoreRef *ref) {
    if (g.old_own == 0 || ref->file != g.old_own) {
        return true;                    /* (not in the file being emptied) */
    }
    char why[256];
    uint8_t *data = store_get(ref, why, sizeof why);
    if (data == NULL) {
        fprintf(stderr, "NuTeX: the far store is damaged: %s\n", why);
        return false;
    }
    StoreRef moved;
    bool ok = append_record(g.own, data, ref->len, ref->sum, &moved);
    free(data);
    if (!ok) {
        fprintf(stderr, "NuTeX: writing the far store %s: %s\n", g.files[g.own - 1].path, strerror(errno));
        return false;
    }
    StoreFile *old = &g.files[g.old_own - 1];
    uint64_t bytes = STORE_HEADER_BYTES + (uint64_t)ref->len;
    if (old->live >= bytes) {
        old->live -= bytes;
    }
    *ref = moved;
    return true;
}

void store_compaction_end(void) {
    if (g.old_own == 0) {
        return;
    }
    file_close(&g.files[g.old_own - 1]);
    g.old_own = 0;
}

StoreStats store_stats(void) {
    StoreStats st;
    memset(&st, 0, sizeof st);
    for (int i = 0; i < STORE_FILES_MAX; ++i) {
        const StoreFile *f = &g.files[i];
        if (f->fd < 0 || !g.init) {
            continue;
        }
        if (!f->own) {
            st.attached_live += f->live;
        }
    }
    st.puts = g.puts;
    st.gets = g.gets;
    st.broken = g.broken;
    return st;
}
