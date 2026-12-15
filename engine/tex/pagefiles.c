/* The files a `nutex serve` client is sent, culled when no server is serving them (pagefiles.h).
 *
 * A server writes its page files next to the document's PDF (pdfout.c, "the pages a `nutex serve` client shows"; glyphs.c). Each
 * one is recorded here, as it is written and before the client is told of it, with its size, modification time (in nanoseconds)
 * and inode, in memory and in the document's list in the cache directory, pages-<hash>.txt (session.c, keyed by the document's
 * names as the list of the files its builds wrote is). The list names the process that owns it, so that it outlives a server that
 * is killed or crashes:
 *
 *     NuTeX page files 1
 *     pid PID                                  (0: no process; the files are leftovers)
 *     SIZE MTIME_S MTIME_NS INODE NAME         (one line per file)
 *
 * A name is the file's name alone, in the PDF's directory: STEM.page-N.pdf, STEM.glyphs-N.bin or STEM.font-N.bin, where STEM is
 * the PDF's name without .pdf and N a number with no leading zero. Any other name, a list longer than PAGEFILES_MAX_BYTES or
 * PAGEFILES_MAX files, or a line that does not parse, makes the whole list unused: NuTeX never removes a file it did not write. A
 * file on a valid list is removed only while it is a regular file (not a link) with the size, modification time and inode recorded:
 * a file the user has put in its place since is the user's, and stays.
 *
 * When a server ends it removes the files it recorded (the one the client shows included: the session is over): on `quit`, at the
 * end of its input, and on SIGTERM, SIGHUP, SIGINT or SIGPIPE, which end it the same way (stop.c). When a process starts (`nutex
 * serve`, `build` or `watch` of the document), the files on the list are removed unless the process that owns it is still running
 * (kill(PID, 0)): a server killed by SIGKILL, or crashed, leaves its files to the next run. A server's own record
 * starts from what it could not remove. The lists are bounded in the cache directory as the sessions are (cache_trim). */
#define _POSIX_C_SOURCE 200809L
#include "pagefiles.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define PAGEFILES_HEADER "NuTeX page files 1\n"
enum { PAGEFILES_MAX = 65536, PAGEFILES_CACHE_FILES = 1024, PAGEFILES_NUMBER_DIGITS_MAX = 18 };
#define PAGEFILES_MAX_BYTES ((off_t)16 << 20)
#define PAGEFILES_CACHE_BYTES ((uint64_t)64 << 20)
#define PAGEFILES_MAX_AGE_S (14L * 24 * 3600)       /* (a session's: session.c, SESSION_MAX_AGE_S) */

typedef struct {
    char *name;                     /* the file's name in the PDF's directory */
    uint64_t size_bytes;
    int64_t mtime_s;
    int64_t mtime_ns;
    uint64_t inode;
} PageFile;

typedef struct {
    bool serving;                   /* pagefiles_start(..., true) and not yet pagefiles_end */
    bool own_list;                  /* the list on disk is this process's: what it writes is recorded there */
    bool full_said;                 /* PAGEFILES_MAX was reached and said */
    bool trimmed;                   /* the lists in the cache directory have been brought within their bounds */
    char *cache_dir;                /* NULL: no list on disk */
    char *list_path;
    char *dir;                      /* the PDF's directory with its slash, or "" */
    char *base;                     /* the PDF's name in it without .pdf */
    PageFile *files;
    size_t count;
} PageFiles;

static PageFiles g_pages;

typedef enum { LIST_NONE, LIST_BAD, LIST_UNREADABLE, LIST_OK } ListRead;

static void files_free(PageFile *files, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(files[i].name);
    }
    free(files);
}

/* The PDF's directory (with its slash, or "") and its name without .pdf, from `pdf_path`. False when the name is empty. */
static bool split_pdf_path(const char *pdf_path, char **dir, char **base) {
    size_t length = strlen(pdf_path);
    if (length > 4 && strcmp(pdf_path + length - 4, ".pdf") == 0) {
        length -= 4;
    }
    size_t base_at = 0;
    for (size_t i = 0; i < length; ++i) {
        if (pdf_path[i] == '/') {
            base_at = i + 1;
        }
    }
    if (base_at == length) {
        return false;
    }
    *dir = xmalloc(base_at + 1);
    memcpy(*dir, pdf_path, base_at);
    (*dir)[base_at] = '\0';
    *base = xmalloc(length - base_at + 1);
    memcpy(*base, pdf_path + base_at, length - base_at);
    (*base)[length - base_at] = '\0';
    return true;
}

/* Whether `name` is BASE.page-N.pdf, BASE.glyphs-N.bin or BASE.font-N.bin, N a number with no leading zero. */
static bool name_ok(const char *base, const char *name) {
    static const struct {
        const char *kind;
        const char *extension;
    } kinds[] = {{".page-", ".pdf"}, {".glyphs-", ".bin"}, {".font-", ".bin"}};
    size_t base_length = strlen(base);
    if (strncmp(name, base, base_length) != 0) {
        return false;
    }
    const char *rest = name + base_length;
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; ++k) {
        size_t kind_length = strlen(kinds[k].kind);
        if (strncmp(rest, kinds[k].kind, kind_length) != 0) {
            continue;
        }
        const char *digits = rest + kind_length;
        size_t ndigits = 0;
        while (digits[ndigits] >= '0' && digits[ndigits] <= '9') {
            ndigits += 1;
        }
        if (ndigits == 0 || ndigits > PAGEFILES_NUMBER_DIGITS_MAX) {
            return false;
        }
        if (digits[0] == '0') {
            return false;
        }
        if (strcmp(digits + ndigits, kinds[k].extension) != 0) {
            return false;
        }
        return true;
    }
    return false;
}

static char *join(const char *dir, const char *name) {
    size_t size = strlen(dir) + strlen(name) + 1;
    char *path = xmalloc(size);
    snprintf(path, size, "%s%s", dir, name);
    return path;
}

/* A decimal number at *at, ended by a space, which *at is moved past: an optional minus sign (when `negative_ok`), then 1 to 19
 * digits. Put in *signed_out (which must then fit int64_t) and *unsigned_out, those that are not NULL. */
static bool parse_number(const char **at, const char *end, bool negative_ok, int64_t *signed_out, uint64_t *unsigned_out) {
    const char *p = *at;
    bool negative = false;
    if (negative_ok && p < end && *p == '-') {
        negative = true;
        p += 1;
    }
    uint64_t value = 0;
    size_t ndigits = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (ndigits >= 19) {
            return false;
        }
        value = value * 10 + (uint64_t)(*p - '0');
        ndigits += 1;
        p += 1;
    }
    if (ndigits == 0 || p >= end || *p != ' ') {
        return false;
    }
    *at = p + 1;
    if (signed_out != NULL) {
        if (value > (uint64_t)INT64_MAX) {
            return false;
        }
        if (negative) {
            *signed_out = -(int64_t)value;
        } else {
            *signed_out = (int64_t)value;
        }
    }
    if (unsigned_out != NULL) {
        *unsigned_out = value;
    }
    return true;
}

/* A file's line of a list, from `line` to `end` (its newline): SIZE MTIME_S MTIME_NS INODE NAME, the name one of the PDF's page
 * files (name_ok). file->name is allocated when true. */
static bool parse_file_line(const char *line, const char *end, const char *base, PageFile *file) {
    const char *at = line;
    if (!parse_number(&at, end, false, NULL, &file->size_bytes)) {
        return false;
    }
    if (!parse_number(&at, end, true, &file->mtime_s, NULL)) {
        return false;
    }
    if (!parse_number(&at, end, false, &file->mtime_ns, NULL)) {
        return false;
    }
    if (file->mtime_ns >= 1000000000) {
        return false;
    }
    if (!parse_number(&at, end, false, NULL, &file->inode)) {
        return false;
    }
    size_t name_length = (size_t)(end - at);
    char *name = xmalloc(name_length + 1);
    memcpy(name, at, name_length);
    name[name_length] = '\0';
    if (!name_ok(base, name)) {
        free(name);
        return false;
    }
    file->name = name;
    return true;
}

/* Reads the list at `path` for the PDF named `base`: its owner and its files (allocated), when LIST_OK. */
static ListRead list_read(const char *path, const char *base, long *pid, PageFile **files_out, size_t *count_out) {
    *pid = 0;
    *files_out = NULL;
    *count_out = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            return LIST_NONE;
        }
        fprintf(stderr, "NuTeX: cannot read %s: %s; the page files earlier servers left are not removed\n", path, strerror(errno));
        return LIST_UNREADABLE;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "NuTeX: cannot look at %s: %s; the page files earlier servers left are not removed\n", path, strerror(errno));
        close(fd);
        return LIST_UNREADABLE;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > PAGEFILES_MAX_BYTES) {
        close(fd);
        return LIST_BAD;
    }
    size_t length = (size_t)st.st_size;
    char *data = xmalloc(length);
    size_t got = 0;
    while (got < length) {
        ssize_t n = read(fd, data + got, length - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "NuTeX: cannot read %s: %s; the page files earlier servers left are not removed\n", path,
                    strerror(errno));
            free(data);
            close(fd);
            return LIST_UNREADABLE;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "NuTeX: closing %s: %s\n", path, strerror(errno));
    }
    if (got != length) {
        free(data);
        return LIST_BAD;                /* (shorter than it was: it changed while read) */
    }
    const char *end = data + length;
    size_t header_length = strlen(PAGEFILES_HEADER);
    if (length < header_length || memcmp(data, PAGEFILES_HEADER, header_length) != 0) {
        free(data);
        return LIST_BAD;
    }
    if (data[length - 1] != '\n' || memchr(data, '\0', length) != NULL) {
        free(data);
        return LIST_BAD;
    }
    const char *at = data + header_length;
    const char *pid_prefix = "pid ";
    size_t pid_prefix_length = strlen(pid_prefix);
    if ((size_t)(end - at) < pid_prefix_length || memcmp(at, pid_prefix, pid_prefix_length) != 0) {
        free(data);
        return LIST_BAD;
    }
    at += pid_prefix_length;
    const char *pid_end = memchr(at, '\n', (size_t)(end - at));
    int64_t pid_value = 0;
    size_t pid_digits = 0;
    for (const char *p = at; p < pid_end; ++p) {
        if (*p < '0' || *p > '9' || pid_digits >= 10) {
            free(data);
            return LIST_BAD;
        }
        pid_value = pid_value * 10 + (*p - '0');
        pid_digits += 1;
    }
    if (pid_digits == 0) {
        free(data);
        return LIST_BAD;
    }
    at = pid_end + 1;
    PageFile *files = NULL;
    size_t count = 0;
    while (at < end) {
        const char *line_end = memchr(at, '\n', (size_t)(end - at));
        PageFile file;
        memset(&file, 0, sizeof file);
        bool ok = true;
        if (count >= PAGEFILES_MAX) {
            ok = false;
        } else if (!parse_file_line(at, line_end, base, &file)) {
            ok = false;
        }
        if (!ok) {
            files_free(files, count);
            free(data);
            return LIST_BAD;
        }
        files = xrealloc(files, (count + 1) * sizeof *files);
        files[count] = file;
        count += 1;
        at = line_end + 1;
    }
    free(data);
    *pid = (long)pid_value;
    *files_out = files;
    *count_out = count;
    return LIST_OK;
}

/* Writes the list at `list_path`: owner `pid`, then the files. With `trim`, the lists in `cache_dir` are then kept within their
 * bounds (once per process: a server rewrites its list at every page file it writes, which must stay quick). Failures are said on
 * stderr: a later run then knows fewer files, and removes fewer. */
static void list_write(const char *cache_dir, const char *list_path, long pid, const PageFile *files, size_t count, bool trim) {
    StrBuf text = {0};
    strbuf_append_text(&text, PAGEFILES_HEADER);
    strbuf_printf(&text, "pid %ld\n", pid);
    for (size_t i = 0; i < count; ++i) {
        strbuf_printf(&text, "%" PRIu64 " %" PRId64 " %" PRId64 " %" PRIu64 " %s\n", files[i].size_bytes, files[i].mtime_s,
                      files[i].mtime_ns, files[i].inode, files[i].name);
    }
    if (!file_write_or_say(list_path, text.data, text.length)) {
        fprintf(stderr, "NuTeX: the page files of this server are removed when it ends, not by a later run if it is killed\n");
    }
    strbuf_free(&text);
    if (!trim) {
        return;
    }
    CacheBound bound;
    bound.prefix = "pages-";
    bound.max_files = PAGEFILES_CACHE_FILES;
    bound.max_bytes = PAGEFILES_CACHE_BYTES;
    bound.max_age_s = PAGEFILES_MAX_AGE_S;
    cache_trim(cache_dir, &bound, list_path);
}

static void list_remove(const char *list_path) {
    if (unlink(list_path) != 0 && errno != ENOENT) {
        fprintf(stderr, "NuTeX: cannot remove %s: %s\n", list_path, strerror(errno));
    }
}

/* Whether process `pid`, which owns a list, is still running (and is not this one). */
static bool owner_running(long pid) {
    if (pid <= 0) {
        return false;
    }
    if (pid == (long)getpid()) {
        return false;
    }
    if (kill((pid_t)pid, 0) == 0) {
        return true;
    }
    if (errno == EPERM) {
        return true;                    /* (a process of another user: running) */
    }
    return false;
}

/* Removes the file `f` in `dir` if it is still as NuTeX wrote it. False when it is and could not be removed (said on stderr); true
 * when it is gone, or is not NuTeX's any more and stays. */
static bool cull(const char *dir, const PageFile *f) {
    char *path = join(dir, f->name);
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) {
            free(path);
            return true;
        }
        fprintf(stderr, "NuTeX: cannot look at %s: %s; it is not removed\n", path, strerror(errno));
        free(path);
        return false;
    }
    bool same = S_ISREG(st.st_mode);
    if ((uint64_t)st.st_size != f->size_bytes) {
        same = false;
    }
    if ((int64_t)st.st_mtim.tv_sec != f->mtime_s || (int64_t)st.st_mtim.tv_nsec != f->mtime_ns) {
        same = false;
    }
    if ((uint64_t)st.st_ino != f->inode) {
        same = false;
    }
    if (!same) {
        free(path);
        return true;                    /* (changed since NuTeX wrote it: someone else's now) */
    }
    if (unlink(path) != 0 && errno != ENOENT) {
        fprintf(stderr, "NuTeX: cannot remove %s: %s\n", path, strerror(errno));
        free(path);
        return false;
    }
    free(path);
    return true;
}

/* Culls every file of `files`, keeping those that could not be removed at the front. Returns how many are kept. */
static size_t cull_all(const char *dir, PageFile *files, size_t count) {
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        if (cull(dir, &files[i])) {
            free(files[i].name);
            continue;
        }
        files[kept] = files[i];
        kept += 1;
    }
    return kept;
}

void pagefiles_start(const char *cache_dir, const char *list_path, const char *pdf_path, bool serving) {
    if (pdf_path == NULL) {
        return;
    }
    char *dir = NULL;
    char *base = NULL;
    if (!split_pdf_path(pdf_path, &dir, &base)) {
        return;
    }
    bool list_usable = cache_dir != NULL && list_path != NULL;
    if (strchr(base, '\n') != NULL) {
        list_usable = false;            /* (a name the list's lines cannot hold) */
    }
    if (serving) {
        g_pages.serving = true;
        g_pages.dir = dir;
        g_pages.base = base;
        if (list_usable) {
            g_pages.cache_dir = xstrdup(cache_dir);
            g_pages.list_path = xstrdup(list_path);
        }
    }
    if (!list_usable) {
        if (!serving) {
            free(dir);
            free(base);
        }
        return;
    }
    long pid = 0;
    PageFile *files = NULL;
    size_t count = 0;
    ListRead read = list_read(list_path, base, &pid, &files, &count);
    switch (read) {
    case LIST_NONE:
        g_pages.own_list = serving;
        break;
    case LIST_BAD:
        fprintf(stderr, "NuTeX: %s is not a list of page files NuTeX wrote; it is not used\n", list_path);
        g_pages.own_list = serving;     /* (replaced by this server's own list: no file on it is removed) */
        break;
    case LIST_UNREADABLE:
        break;
    case LIST_OK:
        if (owner_running(pid)) {
            if (serving) {
                fprintf(stderr, "NuTeX: process %ld serves this document too; the page files of this server are removed when it "
                        "ends, not by a later run if it is killed\n", pid);
            }
            files_free(files, count);
            break;
        }
        count = cull_all(dir, files, count);
        if (serving) {
            g_pages.own_list = true;
            g_pages.files = files;
            g_pages.count = count;
            if (count > 0) {
                list_write(cache_dir, list_path, (long)getpid(), files, count, true);
                g_pages.trimmed = true;
            } else {
                list_remove(list_path);
            }
            break;
        }
        if (count > 0) {
            list_write(cache_dir, list_path, 0, files, count, true);
        } else {
            list_remove(list_path);
        }
        files_free(files, count);
        break;
    }
    if (!serving) {
        free(dir);
        free(base);
    }
}

void pagefiles_written(const char *path) {
    if (!g_pages.serving) {
        return;
    }
    size_t dir_length = strlen(g_pages.dir);
    const char *name = path + dir_length;
    if (strncmp(path, g_pages.dir, dir_length) != 0 || !name_ok(g_pages.base, name)) {
        fprintf(stderr, "NuTeX: %s is not a page file of %s%s.pdf; it is not recorded, and stays\n", path, g_pages.dir, g_pages.base);
        return;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        fprintf(stderr, "NuTeX: cannot look at %s: %s; it is not recorded, and stays\n", path, strerror(errno));
        return;
    }
    PageFile *file = NULL;
    for (size_t i = 0; i < g_pages.count; ++i) {
        if (strcmp(g_pages.files[i].name, name) == 0) {
            file = &g_pages.files[i];
            break;
        }
    }
    if (file == NULL) {
        if (g_pages.count >= PAGEFILES_MAX) {
            if (!g_pages.full_said) {
                fprintf(stderr, "NuTeX: more than %d page files; %s and those after it are not recorded, and stay\n", PAGEFILES_MAX,
                        path);
                g_pages.full_said = true;
            }
            return;
        }
        g_pages.files = xrealloc(g_pages.files, (g_pages.count + 1) * sizeof *g_pages.files);
        file = &g_pages.files[g_pages.count];
        file->name = xstrdup(name);
        g_pages.count += 1;
    }
    file->size_bytes = (uint64_t)st.st_size;
    file->mtime_s = (int64_t)st.st_mtim.tv_sec;
    file->mtime_ns = (int64_t)st.st_mtim.tv_nsec;
    file->inode = (uint64_t)st.st_ino;
    if (g_pages.own_list) {
        list_write(g_pages.cache_dir, g_pages.list_path, (long)getpid(), g_pages.files, g_pages.count, !g_pages.trimmed);
        g_pages.trimmed = true;
    }
}

void pagefiles_end(void) {
    if (!g_pages.serving) {
        return;
    }
    size_t kept = cull_all(g_pages.dir, g_pages.files, g_pages.count);
    if (g_pages.own_list) {
        if (kept > 0) {
            list_write(g_pages.cache_dir, g_pages.list_path, 0, g_pages.files, kept, false);
        } else {
            list_remove(g_pages.list_path);
        }
    }
    files_free(g_pages.files, kept);
    free(g_pages.cache_dir);
    free(g_pages.list_path);
    free(g_pages.dir);
    free(g_pages.base);
    memset(&g_pages, 0, sizeof g_pages);
}
