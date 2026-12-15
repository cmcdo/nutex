/* The TeX tree NuTeX fetches from TeX Live.
 *
 * NuTeX needs no TeX installation: it reads the files of TeX Live 2026 from its own tree under the cache directory, and fetches a
 * package of TeX Live the first time the engine opens one of its files. (NUTEX_TEXMF, when set, names a tree to read instead; it
 * is there for the tests and the oracles, and nothing is fetched then.)
 *
 * The catalogue. TeX Live describes every package in texlive.tlpdb: its files, its dependencies, the length and SHA-512 of its
 * archive. On first use the repository's catalogue is fetched (texlive.tlpdb.xz), checked against texlive.tlpdb.sha512, whose
 * OpenPGP signature is checked with TeX Live's key (openpgp.c; a file:// repository, which is on this machine, is not asked for a
 * signature), and pinned: it is kept as a snapshot, CACHE/texlive/RELEASE-rREVISION-HASH, named in CACHE/texlive/pinned, and used
 * until `nutex update` pins a newer one. Nothing refreshes it silently, so the same document reads the same files. The
 * checksum file is asked for first, alone (its redirect fixes the mirror), then the signature and the catalogue side by side. The
 * snapshot keeps the catalogue as fetched, compressed (SNAPSHOT/texlive.tlpdb.xz, 3 MB where the text is 21 MB), and decompresses
 * it when a package is installed or an index made.
 *
 * The tree is the catalogue's. Every lookup is answered from an index of the files the catalogue lists (texlive_list; tree.c makes
 * and keeps it in SNAPSHOT/index): a file that
 * no package has is absent at once, without the network, and a file some package has is present, whether or not the package was
 * fetched yet, exactly as on a full installation of TeX Live. Only when a file found is read is its package installed
 * (texlive_ensure). So the answer to every lookup is fixed by the pinned catalogue alone, and a fetch changes no answer: it puts on
 * disk the bytes the catalogue's checksum fixed. A warm build and a cold one see the same tree whatever was fetched in between, and
 * the files of the tree stay immutable while a session lives, as tree.c assumes of any tree.
 *
 * Installing. A package is installed with its dependencies (the catalogue's "depend" lines, binaries aside) and with the packages
 * whose map files it adds to pdftex.map. The archives are downloaded side by side (fetch.c), each checked against the catalogue's
 * length and SHA-512 before it is opened, then extracted (tarxz.c) into a staging directory as soon as it has arrived, while the
 * others are still downloading: every name is checked (relative, no "..", inside texmf-dist, never under a link; a symbolic link
 * only to a place inside texmf-dist, with ".." only at the start of its target; a hard link only to a file), must be one of the
 * package's files in the catalogue, and every file of the catalogue must be there. The files are then renamed into the tree (never
 * through a link), pdftex.map is made again, and last the package's
 * manifest (SNAPSHOT/installed/NAME) is written: a package is installed when its manifest exists. Nothing from a package is ever
 * run: TeX Live's "postaction" scripts are install-time hooks (font configuration on Windows, ...), and NuTeX does without them.
 * A file two packages have is taken from the first of them by name, whichever is installed first. All of it happens under an
 * exclusive lock of the snapshot (SNAPSHOT/lock), so that two NuTeX processes sharing a cache do not install into each other;
 * readers take no lock, since a manifest, a generated file and every file of the tree appear by a rename, whole.
 *
 * The format. Building the LaTeX format reads a hundred packages, most of them the patterns of every language: fetched one by one
 * as they are read, that is a hundred round trips. So before the build, texlive_prefetch_format installs at once what the build will
 * read, as data says: the catalogue's AddFormat line of the format (its "fmttriggers", which TeX Live rebuilds the format for, and
 * its engine's package), the package of its .ini file, every language's package when its patterns come from language.dat, and the
 * record of what the last build of the format read (CACHE/texlive/format-NAME.record, written by texlive_record_format: it outlives
 * a snapshot, so a format built from a newly pinned catalogue fetches it all at once too). When the record's packages are all
 * installed nothing is done, and the catalogue is not even read. A prefetch changes no answer of a lookup, only when the bytes come.
 *
 * Generated files. What tlmgr and updmap make on a full installation is made here from the catalogue, in SNAPSHOT/texmf-var, which
 * is searched before texmf-dist as TEXMFSYSVAR is: language.dat and language.def from the AddHyphen lines of every package (all
 * of TeX Live's languages, as a full installation has; the format build loads them all, so their packages are fetched together when
 * language.dat is made), and pdftex.map from the map files of the packages installed, as updmap makes it from all of them.
 *
 * Font maps. A font's line in pdftex.map comes from a map file of some package. pdfTeX uses the first line of a font, and updmap's
 * order puts that line in the map file it would be in on a full installation as long as that map file's package is installed. The
 * package of a font's TFM file is installed once the font was loaded; texlive_routes.h names the fonts whose line comes from another
 * package (the Type 1 Computer Modern of amsfonts, the EC fonts of cm-super, the base 35 fonts of texlive-scripts, ...), and
 * texlive_font_map installs it before the line is looked for. tree.c's caller re-reads pdftex.map when texlive_generation says more
 * packages are present.
 *
 * Failures are explicit: a file the catalogue has that cannot be fetched (offline, the network, a checksum, the disk) is an error
 * naming the file, the package and the cause, never an absence. NUTEX_OFFLINE (--offline) forbids the network; a file:// repository
 * is still read.
 *
 * The year. The catalogue must be of TeX Live 2026 (the release of the oracles NuTeX is compared with). While 2026 is current, tlnet
 * moves on every day: a package updated since the catalogue was pinned no longer matches its checksum, which is said with the remedy,
 * `nutex update`. Once TeX Live 2027 is out, tlnet serves 2027 and the default repository's catalogue is refused for its
 * release; NuTeX then pins from the historic archive of 2026 (tlnet-final), which does not move. */
#define _GNU_SOURCE
#include "texlive.h"
#include "fetch.h"
#include "openpgp.h"
#include "sha512.h"
#include "tarxz.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "texlive_routes.h"

#define DEFAULT_REPOSITORY "https://mirror.ctan.org/systems/texlive/tlnet"
#define HISTORIC_REPOSITORY "https://ftp.math.utah.edu/pub/tex/historic/systems/texlive/" TEXLIVE_RELEASE "/tlnet-final"

enum {
    CHECKSUM_FILE_MAX = 4096,
    SIGNATURE_FILE_MAX = 16 * 1024,
    CATALOGUE_XZ_MAX = 64 * 1024 * 1024,
    CATALOGUE_MAX = 512 * 1024 * 1024,
    LOCK_WAIT_MS = 10 * 60 * 1000,      /* another NuTeX may be downloading a large package */
    LOCK_POLL_MS = 50,
    WHY_MAX = 1024,
    SNAPSHOT_ID_MAX = 64,
    EXTRACT_RATIO = 64,                 /* an archive may decompress to this many times its length, and EXTRACT_SLACK more */
    MAP_LINE_MAX = 64 * 1024
};
#define EXTRACT_SLACK ((uint64_t)64 * 1024 * 1024)
#define CATALOGUE_FILE "texlive.tlpdb.xz"   /* the snapshot's catalogue, as fetched */

/* ---- the catalogue ---- */

typedef struct {
    const char *name;
    const char *category;
    long revision;
    bool relocated;                 /* the archive's paths are relative to texmf-dist ("RELOC/" in the catalogue) */
    uint64_t container_size;
    const char *container_sha512;   /* NULL: the package has no archive */
    const char **depends;
    size_t ndepends;
    const char **executes;
    size_t nexecutes;
    const char **runfiles;          /* as the catalogue writes them: "RELOC/..." or "texmf-dist/..." or another root */
    size_t nrunfiles;
} Package;

/* A path under texmf-dist that two packages have, and the one it is taken from. */
typedef struct {
    const char *suffix;             /* under texmf-dist/ */
    const char *owner;
} Duplicate;

typedef struct {
    char *text;                     /* the catalogue, cut into lines (the pointers above point into it) */
    Package *packages;              /* sorted by name */
    size_t count;
    Duplicate *duplicates;          /* sorted by suffix */
    size_t nduplicates;
} Catalogue;

static struct {
    bool prepared;
    bool offline;
    char *root;                     /* CACHE/texlive */
    char *snapshot;                 /* the pinned snapshot's directory */
    char snapshot_id[SNAPSHOT_ID_MAX];
    char *roots;                    /* SNAPSHOT/texmf-var:SNAPSHOT/texmf-dist */
    char *repository;               /* where packages come from */
    Catalogue *catalogue;           /* read when something is installed or indexed */
    Fetcher *fetcher;
    char **present;                 /* packages known to be installed, sorted */
    size_t npresent;
    size_t present_capacity;
    bool generated_present[3];      /* the generated files known to exist */
    unsigned long generation;
    TexliveProgress progress;
    void *progress_context;
    bool recording;                 /* a format is being built: the packages read are noted for its record */
    char **used;                    /* the packages read since, each once */
    size_t nused;
    size_t used_capacity;
} g;

typedef enum { GENERATED_PDFTEX_MAP, GENERATED_LANGUAGE_DAT, GENERATED_LANGUAGE_DEF } Generated;

static const char *const GENERATED_OWNER[3] = {"@pdftex.map", "@language.dat", "@language.def"};
static const char *const GENERATED_PATH[3] = {
    "texmf-var/fonts/map/pdftex/updmap/pdftex.map",
    "texmf-var/tex/generic/config/language.dat",
    "texmf-var/tex/generic/config/language.def"
};

/* ---- small helpers ---- */

static bool starts_with(const char *text, const char *prefix) {
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

static char *join(const char *a, const char *b) {
    size_t size = strlen(a) + 1 + strlen(b) + 1;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/%s", a, b);
    return path;
}

static bool exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

/* The directory part of `path`, made with the directories above it. */
static bool make_parent(const char *path, char *why, size_t why_size) {
    char *copy = xstrdup(path);
    char *slash = strrchr(copy, '/');
    bool ok = true;
    if (slash != NULL && slash != copy) {
        *slash = 0;
        ok = make_directories(copy, why, why_size);
    }
    free(copy);
    return ok;
}

/* Removes `path` and everything under it, without following links. Failures are said on stderr: what is left is a staging
 * directory nobody reads, and the next install makes its own. */
static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d == NULL) {
            fprintf(stderr, "NuTeX: cannot read %s to remove it: %s\n", path, strerror(errno));
            return;
        }
        for (;;) {
            struct dirent *entry = readdir(d);
            if (entry == NULL) {
                break;
            }
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            char *child = join(path, entry->d_name);
            remove_tree(child);
            free(child);
        }
        closedir(d);
        if (rmdir(path) != 0) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", path, strerror(errno));
        }
        return;
    }
    if (unlink(path) != 0) {
        fprintf(stderr, "NuTeX: cannot remove %s: %s\n", path, strerror(errno));
    }
}

static void sleep_ms(long ms) {
    struct timespec delay;
    delay.tv_sec = ms / 1000;
    delay.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {
    }
}

/* An exclusive lock of the file `path` (made if missing): a descriptor to close to release it, or -1 with the reason. */
static int lock_file(const char *path, char *why, size_t why_size) {
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) {
        snprintf(why, why_size, "cannot open the lock %s: %s", path, strerror(errno));
        return -1;
    }
    long waited_ms = 0;
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            return fd;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            snprintf(why, why_size, "cannot lock %s: %s", path, strerror(errno));
            close(fd);
            return -1;
        }
        if (waited_ms >= LOCK_WAIT_MS) {
            snprintf(why, why_size, "another NuTeX has held the lock %s for %ld minutes", path, waited_ms / 60000);
            close(fd);
            return -1;
        }
        sleep_ms(LOCK_POLL_MS);
        waited_ms += LOCK_POLL_MS;
    }
}

static void unlock_file(int fd) {
    if (fd >= 0 && close(fd) != 0) {
        fprintf(stderr, "NuTeX: releasing a lock: %s\n", strerror(errno));
    }
}

/* Reads the whole file at `path` into `out` (which it sets). */
static bool read_whole(const char *path, StrBuf *out, char *why, size_t why_size) {
    memset(out, 0, sizeof *out);
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        snprintf(why, why_size, "cannot open %s: %s", path, strerror(errno));
        return false;
    }
    uint8_t chunk[65536];
    for (;;) {
        size_t got = fread(chunk, 1, sizeof chunk, file);
        if (got == 0) {
            break;
        }
        strbuf_append_bytes(out, chunk, got);
    }
    bool failed = ferror(file) != 0;
    if (fclose(file) != 0) {
        failed = true;
    }
    if (failed) {
        snprintf(why, why_size, "cannot read %s: %s", path, strerror(errno));
        strbuf_free(out);
        return false;
    }
    return true;
}

static bool write_whole(const char *path, const StrBuf *text, char *why, size_t why_size) {
    if (!make_parent(path, why, why_size)) {
        return false;
    }
    return file_write_atomic(path, text->data, text->length, why, why_size);
}

/* ---- reading the catalogue ---- */

/* Appends `value`; the array's capacity is the smallest power of two from 4 up that holds *count, so it grows when *count is one. */
static void push_string(const char ***array, size_t *count, const char *value) {
    size_t n = *count;
    bool full = n == 0 || (n >= 4 && (n & (n - 1)) == 0);
    if (full) {
        size_t capacity = 4;
        if (n >= 4) {
            capacity = n * 2;
        }
        *array = xrealloc((void *)*array, capacity * sizeof **array);
    }
    (*array)[*count] = value;
    *count += 1;
}

static int compare_packages(const void *a, const void *b) {
    const Package *x = a;
    const Package *y = b;
    return strcmp(x->name, y->name);
}

static const Package *find_package(const Catalogue *c, const char *name) {
    Package key;
    memset(&key, 0, sizeof key);
    key.name = name;
    return bsearch(&key, c->packages, c->count, sizeof *c->packages, compare_packages);
}

/* The part of a runfile under texmf-dist ("RELOC/x" and "texmf-dist/x" give "x"), or NULL for a file elsewhere. */
static const char *texmf_suffix(const char *runfile) {
    if (starts_with(runfile, "RELOC/")) {
        return runfile + 6;
    }
    if (starts_with(runfile, "texmf-dist/")) {
        return runfile + 11;
    }
    return NULL;
}

/* A package NuTeX may install: TeX Live's own records (00texlive.*) are not packages, and a package without an archive has
 * nothing to install. */
static bool installable(const Package *p) {
    return !starts_with(p->name, "00texlive.") && p->container_sha512 != NULL;
}

typedef struct {
    const char *suffix;
    const char *owner;
} Owned;

static int compare_owned(const void *a, const void *b) {
    const Owned *x = a;
    const Owned *y = b;
    int c = strcmp(x->suffix, y->suffix);
    if (c != 0) {
        return c;
    }
    return strcmp(x->owner, y->owner);
}

static int compare_duplicate(const void *a, const void *b) {
    const Duplicate *x = a;
    const Duplicate *y = b;
    return strcmp(x->suffix, y->suffix);
}

/* The package a file under texmf-dist is taken from when two packages have it, or NULL when only one has it. */
static const char *duplicate_owner(const Catalogue *c, const char *suffix) {
    Duplicate key;
    key.suffix = suffix;
    key.owner = NULL;
    if (c->nduplicates == 0) {
        return NULL;
    }
    const Duplicate *found = bsearch(&key, c->duplicates, c->nduplicates, sizeof *c->duplicates, compare_duplicate);
    if (found == NULL) {
        return NULL;
    }
    return found->owner;
}

static void catalogue_free(Catalogue *c) {
    if (c == NULL) {
        return;
    }
    for (size_t i = 0; i < c->count; ++i) {
        free((void *)c->packages[i].depends);
        free((void *)c->packages[i].executes);
        free((void *)c->packages[i].runfiles);
    }
    free(c->packages);
    free(c->duplicates);
    free(c->text);
    free(c);
}

/* Parses the catalogue `text` (taken). NULL with the reason when it is not one. */
static Catalogue *catalogue_parse(char *text, size_t length, char *why, size_t why_size) {
    Catalogue *c = xcalloc(1, sizeof *c);
    c->text = text;
    size_t capacity = 0;
    Package *current = NULL;
    bool in_runfiles = false;
    size_t at = 0;
    while (at < length) {
        char *line = text + at;
        char *newline = memchr(line, '\n', length - at);
        size_t line_length = length - at;
        if (newline != NULL) {
            line_length = (size_t)(newline - line);
            *newline = 0;
            at += line_length + 1;
        } else {
            at = length;
            /* (the caller put a NUL after the text) */
        }
        if (line_length > 0 && line[line_length - 1] == '\r') {
            line[line_length - 1] = 0;
            line_length -= 1;
        }
        if (line_length == 0) {
            current = NULL;
            in_runfiles = false;
            continue;
        }
        if (starts_with(line, "name ")) {
            c->packages = xgrow(c->packages, &capacity, c->count + 1, sizeof *c->packages, 1024);
            current = &c->packages[c->count];
            c->count += 1;
            memset(current, 0, sizeof *current);
            current->name = line + 5;
            current->category = "";
            in_runfiles = false;
            continue;
        }
        if (current == NULL) {
            catalogue_free(c);
            snprintf(why, why_size, "the catalogue has a line outside a package: %.80s", line);
            return NULL;
        }
        if (line[0] == ' ') {
            if (in_runfiles) {
                char *path = line + 1;
                char *space = strchr(path, ' ');
                if (space != NULL) {
                    *space = 0;             /* (attributes after the path) */
                }
                push_string(&current->runfiles, &current->nrunfiles, path);
            }
            continue;
        }
        in_runfiles = false;
        if (starts_with(line, "category ")) {
            current->category = line + 9;
        } else if (starts_with(line, "revision ")) {
            current->revision = strtol(line + 9, NULL, 10);
        } else if (strcmp(line, "relocated 1") == 0) {
            current->relocated = true;
        } else if (starts_with(line, "containersize ")) {
            current->container_size = strtoull(line + 14, NULL, 10);
        } else if (starts_with(line, "containerchecksum ")) {
            current->container_sha512 = line + 18;
        } else if (starts_with(line, "depend ")) {
            push_string(&current->depends, &current->ndepends, line + 7);
        } else if (starts_with(line, "execute ")) {
            push_string(&current->executes, &current->nexecutes, line + 8);
        } else if (starts_with(line, "runfiles")) {
            in_runfiles = true;
        }
    }
    if (c->count == 0) {
        catalogue_free(c);
        snprintf(why, why_size, "the catalogue lists no package");
        return NULL;
    }
    qsort(c->packages, c->count, sizeof *c->packages, compare_packages);
    for (size_t i = 1; i < c->count; ++i) {
        if (strcmp(c->packages[i - 1].name, c->packages[i].name) == 0) {
            snprintf(why, why_size, "the catalogue lists the package %s twice", c->packages[i].name);
            catalogue_free(c);
            return NULL;
        }
    }
    for (size_t i = 0; i < c->count; ++i) {
        const char *sum = c->packages[i].container_sha512;
        if (sum != NULL && strlen(sum) != 128) {
            snprintf(why, why_size, "the catalogue's checksum of %s is not a SHA-512", c->packages[i].name);
            catalogue_free(c);
            return NULL;
        }
    }
    /* the files two packages have: taken from the first package by name */
    size_t total = 0;
    for (size_t i = 0; i < c->count; ++i) {
        if (installable(&c->packages[i])) {
            total += c->packages[i].nrunfiles;
        }
    }
    Owned *all = xmalloc((total + 1) * sizeof *all);
    size_t used = 0;
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nrunfiles; ++k) {
            const char *suffix = texmf_suffix(p->runfiles[k]);
            if (suffix != NULL) {
                all[used].suffix = suffix;
                all[used].owner = p->name;
                used += 1;
            }
        }
    }
    qsort(all, used, sizeof *all, compare_owned);
    size_t duplicate_capacity = 0;
    for (size_t i = 1; i < used; ++i) {
        if (strcmp(all[i - 1].suffix, all[i].suffix) != 0) {
            continue;
        }
        if (c->nduplicates > 0 && strcmp(c->duplicates[c->nduplicates - 1].suffix, all[i].suffix) == 0) {
            continue;
        }
        c->duplicates = xgrow(c->duplicates, &duplicate_capacity, c->nduplicates + 1, sizeof *c->duplicates, 16);
        c->duplicates[c->nduplicates].suffix = all[i - 1].suffix;
        c->duplicates[c->nduplicates].owner = all[i - 1].owner;     /* (the smallest name: the array is sorted by owner too) */
        c->nduplicates += 1;
    }
    free(all);
    return c;
}

/* A "depend KEY/VALUE" line of 00texlive.config. */
static const char *config_value(const Catalogue *c, const char *key) {
    const Package *config = find_package(c, "00texlive.config");
    if (config == NULL) {
        return NULL;
    }
    size_t key_length = strlen(key);
    for (size_t i = 0; i < config->ndepends; ++i) {
        const char *d = config->depends[i];
        if (strncmp(d, key, key_length) == 0 && d[key_length] == '/') {
            return d + key_length + 1;
        }
    }
    return NULL;
}

/* The catalogue of the snapshot is kept as it was fetched, compressed (SNAPSHOT/texlive.tlpdb.xz: 3 MB rather than 21 MB), and
 * decompressed when something is installed or indexed: a few tens of milliseconds, beside a download. */
static bool catalogue_load(char *why, size_t why_size) {
    if (g.catalogue != NULL) {
        return true;
    }
    char *path = join(g.snapshot, CATALOGUE_FILE);
    StrBuf packed = {0};
    bool ok = read_whole(path, &packed, why, why_size);
    if (!ok) {
        free(path);
        return false;
    }
    StrBuf text = {0};
    char inner[WHY_MAX];
    ok = xz_decompress(packed.data, packed.length, CATALOGUE_MAX, &text, inner, sizeof inner);
    strbuf_free(&packed);
    if (!ok) {
        snprintf(why, why_size, "the catalogue %.300s: %.600s", path, inner);
        free(path);
        strbuf_free(&text);
        return false;
    }
    free(path);
    strbuf_append(&text, 0);
    g.catalogue = catalogue_parse((char *)text.data, text.length - 1, why, why_size);
    return g.catalogue != NULL;
}

/* ---- fetching and pinning the catalogue ---- */

static bool offline_https(const char *repository) {
    return g.offline && starts_with(repository, "https://");
}

/* Fetches the catalogue of `repository` and checks it: its checksum file, the signature of that (for https://), the catalogue's
 * SHA-512. The checksum file is asked for first, alone, so that the mirror it is sent to serves the rest; the signature and the
 * catalogue come side by side. *packed receives the catalogue as fetched (xz), *text the catalogue, *hex its SHA-512, *base the
 * mirror it came from. */
static bool fetch_catalogue(const char *repository, StrBuf *packed, StrBuf *text, char hex[SHA512_HEX_BYTES], char **base, char *why,
                            size_t why_size) {
    char inner[WHY_MAX];
    if (offline_https(repository)) {
        snprintf(why, why_size, "no TeX Live catalogue is pinned in the cache yet, and NuTeX is offline (NUTEX_OFFLINE): run once "
                 "with the network to fetch the catalogue of TeX Live %s from %s", TEXLIVE_RELEASE, repository);
        return false;
    }
    Fetcher *f = fetch_open(repository, g.offline, inner, sizeof inner);
    if (f == NULL) {
        snprintf(why, why_size, "the TeX Live catalogue: %s", inner);
        return false;
    }
    fprintf(stderr, "NuTeX: fetching the catalogue of TeX Live %s from %s\n", TEXLIVE_RELEASE, repository);
    StrBuf checksum = {0};
    bool ok = fetch_get(f, "tlpkg/texlive.tlpdb.sha512", CHECKSUM_FILE_MAX, &checksum, inner, sizeof inner);
    if (!ok) {
        snprintf(why, why_size, "the TeX Live catalogue's checksum: %s", inner);
    }
    bool signed_repository = starts_with(repository, "https://");
    FetchJob jobs[2];
    memset(jobs, 0, sizeof jobs);
    jobs[0].relative = "tlpkg/texlive.tlpdb.xz";
    jobs[0].max_bytes = CATALOGUE_XZ_MAX;
    jobs[1].relative = "tlpkg/texlive.tlpdb.sha512.asc";
    jobs[1].max_bytes = SIGNATURE_FILE_MAX;
    size_t njobs = 1;
    if (signed_repository) {
        njobs = 2;
    }
    if (ok) {
        fetch_run(f, jobs, njobs, NULL, NULL);
        if (!jobs[0].ok) {
            snprintf(why, why_size, "the TeX Live catalogue: %s", jobs[0].why);
            ok = false;
        } else if (signed_repository && !jobs[1].ok) {
            snprintf(why, why_size, "the signature of the TeX Live catalogue: %s", jobs[1].why);
            ok = false;
        }
    }
    if (ok && signed_repository) {
        ok = openpgp_verify_texlive(checksum.data, checksum.length, jobs[1].memory.data, jobs[1].memory.length, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "the TeX Live catalogue's checksum file from %s is not signed by TeX Live: %s", fetch_base(f), inner);
        }
    }
    char expected[SHA512_HEX_BYTES];
    if (ok) {
        if (checksum.length < 128) {
            snprintf(why, why_size, "the TeX Live catalogue's checksum file is too short");
            ok = false;
        } else {
            for (size_t i = 0; i < 128; ++i) {
                char ch = (char)checksum.data[i];
                bool hex_digit = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                if (!hex_digit) {
                    ok = false;
                }
                expected[i] = ch;
            }
            expected[128] = 0;
            if (!ok) {
                snprintf(why, why_size, "the TeX Live catalogue's checksum file does not begin with a SHA-512");
            }
        }
    }
    if (ok) {
        ok = xz_decompress(jobs[0].memory.data, jobs[0].memory.length, CATALOGUE_MAX, text, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "the TeX Live catalogue from %s: %s", fetch_base(f), inner);
        }
    }
    if (ok) {
        sha512_hex(text->data, text->length, hex);
        if (strcmp(hex, expected) != 0) {
            snprintf(why, why_size, "the TeX Live catalogue from %s does not match its checksum (SHA-512 %.16s..., expected %.16s...)",
                     fetch_base(f), hex, expected);
            ok = false;
        }
    }
    if (ok) {
        *base = xstrdup(fetch_base(f));
        *packed = jobs[0].memory;
        memset(&jobs[0].memory, 0, sizeof jobs[0].memory);
    }
    strbuf_free(&checksum);
    strbuf_free(&jobs[0].memory);
    strbuf_free(&jobs[1].memory);
    fetch_close(f);
    return ok;
}

/* Writes the pin: the snapshot's id and the repository. */
static bool write_pin(const char *id, const char *repository, char *why, size_t why_size) {
    StrBuf pin = {0};
    strbuf_printf(&pin, "%s\n%s\n", id, repository);
    char *path = join(g.root, "pinned");
    bool ok = write_whole(path, &pin, why, why_size);
    free(path);
    strbuf_free(&pin);
    return ok;
}

/* Fetches the catalogue of `repository` (or of the historic archive of the release, when the repository has moved on to the next
 * release), keeps it as a snapshot and pins it. *pinned receives the catalogue (parsed). Called with CACHE/texlive/lock held. */
static bool pin_catalogue(const char *repository, Catalogue **pinned, char *why, size_t why_size) {
    *pinned = NULL;
    StrBuf packed = {0};
    StrBuf text = {0};
    char hex[SHA512_HEX_BYTES];
    char *base = NULL;
    if (!fetch_catalogue(repository, &packed, &text, hex, &base, why, why_size)) {
        strbuf_free(&packed);
        strbuf_free(&text);
        return false;
    }
    strbuf_append(&text, 0);
    Catalogue *c = catalogue_parse((char *)text.data, text.length - 1, why, why_size);
    /* (the catalogue owns the text now, whether or not it parsed) */
    if (c == NULL) {
        strbuf_free(&packed);
        free(base);
        return false;
    }
    const char *release = config_value(c, "release");
    const char *revision = config_value(c, "revision");
    if (release == NULL || revision == NULL) {
        snprintf(why, why_size, "the catalogue from %s does not say its release and revision (00texlive.config)", base);
        catalogue_free(c);
        strbuf_free(&packed);
        free(base);
        return false;
    }
    if (strcmp(release, TEXLIVE_RELEASE) != 0) {
        bool later = strcmp(release, TEXLIVE_RELEASE) > 0;
        bool default_repository = strcmp(repository, DEFAULT_REPOSITORY) == 0;
        char release_copy[32];
        snprintf(release_copy, sizeof release_copy, "%s", release);
        catalogue_free(c);
        strbuf_free(&packed);
        if (later && default_repository) {
            fprintf(stderr, "NuTeX: %s now serves TeX Live %s; NuTeX uses TeX Live %s, from its historic archive %s\n", base, release_copy,
                    TEXLIVE_RELEASE, HISTORIC_REPOSITORY);
            free(base);
            return pin_catalogue(HISTORIC_REPOSITORY, pinned, why, why_size);
        }
        snprintf(why, why_size, "the repository %s serves TeX Live %s; NuTeX uses TeX Live %s", base, release_copy, TEXLIVE_RELEASE);
        free(base);
        return false;
    }
    char id[SNAPSHOT_ID_MAX];
    snprintf(id, sizeof id, "%s-r%.12s-%.12s", TEXLIVE_RELEASE, revision, hex);
    char *dir = join(g.root, id);
    char *catalogue_file = join(dir, "catalogue");
    bool ok = true;
    if (exists(catalogue_file)) {
        /* the same catalogue, pinned before: its full checksum must be the one just fetched */
        StrBuf old = {0};
        ok = read_whole(catalogue_file, &old, why, why_size);
        if (ok) {
            strbuf_append(&old, 0);
            char *line = strstr((char *)old.data, "\nsha512 ");
            if (line == NULL || strncmp(line + 8, hex, 128) != 0) {
                snprintf(why, why_size, "the snapshot %s holds another catalogue than the one fetched (remove it from the cache)", dir);
                ok = false;
            }
        }
        strbuf_free(&old);
        char *packed_path = join(dir, CATALOGUE_FILE);
        if (ok && !exists(packed_path)) {
            ok = write_whole(packed_path, &packed, why, why_size);
        }
        free(packed_path);
    } else {
        char staging_name[64];
        snprintf(staging_name, sizeof staging_name, "new-%ld", (long)getpid());
        char *staging = join(g.root, staging_name);
        remove_tree(staging);
        const char *const subdirectories[] = {"texmf-dist", "texmf-var", "installed", "index", "staging"};
        for (size_t i = 0; ok && i < sizeof subdirectories / sizeof subdirectories[0]; ++i) {
            char *sub = join(staging, subdirectories[i]);
            ok = make_directories(sub, why, why_size);
            free(sub);
        }
        if (ok) {
            char *packed_path = join(staging, CATALOGUE_FILE);
            ok = write_whole(packed_path, &packed, why, why_size);
            free(packed_path);
        }
        if (ok) {
            StrBuf about = {0};
            strbuf_printf(&about, "nutex-catalogue 1 %s\nsha512 %s\nrepository %s\nrelease %s\nrevision %s\n", id, hex, base, release,
                          revision);
            char *path = join(staging, "catalogue");
            ok = write_whole(path, &about, why, why_size);
            free(path);
            strbuf_free(&about);
        }
        if (ok && rename(staging, dir) != 0) {
            if (errno == EEXIST || errno == ENOTEMPTY) {
                remove_tree(staging);       /* another NuTeX made the same snapshot first */
            } else {
                snprintf(why, why_size, "cannot rename %s to %s: %s", staging, dir, strerror(errno));
                ok = false;
            }
        }
        if (!ok) {
            remove_tree(staging);
        }
        free(staging);
    }
    if (ok) {
        ok = write_pin(id, base, why, why_size);
    }
    if (ok) {
        fprintf(stderr, "NuTeX: pinned the catalogue of TeX Live %s, revision %s (%s)\n", TEXLIVE_RELEASE, revision, id);
        *pinned = c;
    } else {
        catalogue_free(c);
    }
    strbuf_free(&packed);
    free(base);
    free(catalogue_file);
    free(dir);
    return ok;
}

/* Reads the pin: the snapshot's id and its repository. False when there is none or it names no snapshot (with its catalogue). */
static bool read_pin(char id[SNAPSHOT_ID_MAX], char **repository) {
    char *path = join(g.root, "pinned");
    StrBuf pin = {0};
    char why[WHY_MAX];
    bool ok = read_whole(path, &pin, why, sizeof why);
    free(path);
    if (!ok) {
        return false;
    }
    strbuf_append(&pin, 0);
    char *text = (char *)pin.data;
    char *newline = strchr(text, '\n');
    if (newline == NULL || (size_t)(newline - text) >= SNAPSHOT_ID_MAX || newline == text) {
        strbuf_free(&pin);
        return false;
    }
    *newline = 0;
    char *second = newline + 1;
    char *end = strchr(second, '\n');
    if (end == NULL || end == second) {
        strbuf_free(&pin);
        return false;
    }
    *end = 0;
    if (strchr(text, '/') != NULL || text[0] == '.') {
        strbuf_free(&pin);
        return false;
    }
    snprintf(id, SNAPSHOT_ID_MAX, "%s", text);
    *repository = xstrdup(second);
    strbuf_free(&pin);
    char *dir = join(g.root, id);
    char *catalogue_file = join(dir, "catalogue");
    char *packed_file = join(dir, CATALOGUE_FILE);
    bool there = exists(catalogue_file) && exists(packed_file);
    free(catalogue_file);
    free(packed_file);
    free(dir);
    if (!there) {
        free(*repository);
        *repository = NULL;
        return false;
    }
    return true;
}

static const char *chosen_repository(void) {
    const char *repository = getenv("NUTEX_TEXLIVE_REPOSITORY");
    if (repository != NULL && repository[0] != 0) {
        return repository;
    }
    return DEFAULT_REPOSITORY;
}

static bool start(char *why, size_t why_size) {
    if (g.root != NULL) {
        return true;
    }
    const char *offline = getenv("NUTEX_OFFLINE");
    g.offline = offline != NULL && offline[0] != 0 && strcmp(offline, "0") != 0;
    char *cache = nutex_cache_dir();
    if (cache == NULL) {
        snprintf(why, why_size, "no cache directory for the TeX Live tree (set HOME or NUTEX_CACHE_DIR)");
        return false;
    }
    char *root = join(cache, "texlive");
    free(cache);
    if (!make_directories(root, why, why_size)) {
        free(root);
        return false;
    }
    g.root = root;
    return true;
}

static void use_snapshot(const char *id, char *pinned_repository) {
    snprintf(g.snapshot_id, sizeof g.snapshot_id, "%s", id);
    g.snapshot = join(g.root, id);
    size_t size = 2 * strlen(g.snapshot) + 32;
    g.roots = xmalloc(size);
    snprintf(g.roots, size, "%s/texmf-var:%s/texmf-dist", g.snapshot, g.snapshot);
    const char *repository = getenv("NUTEX_TEXLIVE_REPOSITORY");
    if (repository != NULL && repository[0] != 0) {
        g.repository = xstrdup(repository);
        free(pinned_repository);
    } else {
        g.repository = pinned_repository;
    }
    g.prepared = true;
}

bool texlive_prepare(char *why, size_t why_size) {
    if (g.prepared) {
        return true;
    }
    if (!start(why, why_size)) {
        return false;
    }
    char id[SNAPSHOT_ID_MAX];
    char *repository = NULL;
    if (read_pin(id, &repository)) {
        use_snapshot(id, repository);
        return true;
    }
    char *lock_path = join(g.root, "lock");
    char inner[WHY_MAX];
    int lock = lock_file(lock_path, inner, sizeof inner);
    free(lock_path);
    if (lock < 0) {
        snprintf(why, why_size, "the TeX Live catalogue: %s", inner);
        return false;
    }
    bool ok = true;
    Catalogue *pinned = NULL;
    if (!read_pin(id, &repository)) {
        ok = pin_catalogue(chosen_repository(), &pinned, why, why_size);
        if (ok && !read_pin(id, &repository)) {
            snprintf(why, why_size, "the catalogue just pinned cannot be read back from %s", g.root);
            ok = false;
        }
    }
    unlock_file(lock);
    if (ok) {
        use_snapshot(id, repository);
        g.catalogue = pinned;           /* (parsed once: the snapshot's catalogue is the one just pinned) */
    } else {
        catalogue_free(pinned);
    }
    return ok;
}

const char *texlive_roots(void) {
    if (!g.prepared) {
        return NULL;
    }
    return g.roots;
}

const char *texlive_snapshot_id(void) {
    if (!g.prepared) {
        return NULL;
    }
    return g.snapshot_id;
}

int texlive_update(void) {
    char why[WHY_MAX];
    if (!start(why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 2;
    }
    /* the update asks the repository chosen now (the default's redirector, not the mirror it chose last time) */
    const char *repository = chosen_repository();
    char *lock_path = join(g.root, "lock");
    int lock = lock_file(lock_path, why, sizeof why);
    free(lock_path);
    if (lock < 0) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 2;
    }
    Catalogue *pinned = NULL;
    bool ok = pin_catalogue(repository, &pinned, why, sizeof why);
    unlock_file(lock);
    catalogue_free(pinned);
    if (!ok) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 2;
    }
    return 0;
}

int texlive_verify_cli(const char *file, const char *signature) {
    char why[WHY_MAX];
    StrBuf data = {0};
    StrBuf sig = {0};
    if (!read_whole(file, &data, why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 2;
    }
    if (!read_whole(signature, &sig, why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        strbuf_free(&data);
        return 2;
    }
    bool ok = openpgp_verify_texlive(data.data, data.length, sig.data, sig.length, why, sizeof why);
    strbuf_free(&data);
    strbuf_free(&sig);
    if (!ok) {
        printf("bad signature: %s\n", why);
        return 1;
    }
    printf("good signature\n");
    return 0;
}

/* ---- the index ---- */

/* The rank of a file `rest` under tex/ (its path below tex/): -1 for tex/latex-dev, which pdfLaTeX never searches. */
static int tex_rank(const char *rest) {
    if (starts_with(rest, "latex/")) {
        return 0;
    }
    if (starts_with(rest, "generic/")) {
        return 1;
    }
    if (starts_with(rest, "latex-dev/")) {
        return -1;
    }
    return 2;
}

char *texlive_index_path(const char *sub) {
    if (!g.prepared) {
        return NULL;
    }
    char name[256];
    snprintf(name, sizeof name, "index/%.200s.idx", sub);
    for (char *p = name + 6; *p != 0; ++p) {
        if (*p == '/') {
            *p = '_';
        }
    }
    return join(g.snapshot, name);
}

bool texlive_list(const char *sub, TexliveVisit visit, void *context, char *why, size_t why_size) {
    if (!g.prepared) {
        snprintf(why, why_size, "the TeX Live tree is not prepared");
        return false;
    }
    if (!catalogue_load(why, why_size)) {
        return false;
    }
    const Catalogue *c = g.catalogue;
    size_t sub_length = strlen(sub);
    bool tex = strcmp(sub, "tex") == 0;
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nrunfiles; ++k) {
            const char *suffix = texmf_suffix(p->runfiles[k]);
            if (suffix == NULL || strncmp(suffix, sub, sub_length) != 0 || suffix[sub_length] != '/') {
                continue;
            }
            const char *rest = suffix + sub_length + 1;
            int rank = 2;
            if (tex) {
                rank = tex_rank(rest);
                if (rank < 0) {
                    continue;
                }
            }
            visit(context, 1, rank, rest, p->name);
        }
    }
    for (int k = 0; k < 3; ++k) {
        const char *generated = GENERATED_PATH[k] + strlen("texmf-var/");
        if (strncmp(generated, sub, sub_length) != 0 || generated[sub_length] != '/') {
            continue;
        }
        const char *rest = generated + sub_length + 1;
        int rank = 2;
        if (tex) {
            rank = tex_rank(rest);
        }
        visit(context, 0, rank, rest, GENERATED_OWNER[k]);
    }
    return true;
}

/* ---- packages present ---- */

static int compare_names(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

static bool known_present(const char *name) {
    if (g.npresent == 0) {
        return false;                   /* (bsearch is not given the NULL of an empty array) */
    }
    const char *key = name;
    return bsearch(&key, g.present, g.npresent, sizeof *g.present, compare_names) != NULL;
}

static void note_present(const char *name) {
    if (known_present(name)) {
        return;
    }
    g.present = xgrow(g.present, &g.present_capacity, g.npresent + 1, sizeof *g.present, 64);
    size_t at = g.npresent;
    while (at > 0 && strcmp(g.present[at - 1], name) > 0) {
        g.present[at] = g.present[at - 1];
        at -= 1;
    }
    g.present[at] = xstrdup(name);
    g.npresent += 1;
    g.generation += 1;
}

static char *manifest_path(const char *name) {
    size_t size = strlen(g.snapshot) + strlen(name) + 32;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/installed/%s", g.snapshot, name);
    return path;
}

/* The first line of a package's manifest: what says it is installed in this snapshot. */
static void manifest_head(const char *name, char *out, size_t size) {
    snprintf(out, size, "nutex-package 1 %s %s\n", name, g.snapshot_id);
}

/* Whether `name` is installed: known to this process, or its manifest (written last by an install) is there with its first line. */
static bool package_installed(const char *name) {
    if (known_present(name)) {
        return true;
    }
    char *path = manifest_path(name);
    FILE *file = fopen(path, "rb");
    free(path);
    if (file == NULL) {
        return false;
    }
    char expected[512];
    manifest_head(name, expected, sizeof expected);
    char line[512];
    bool same = fgets(line, sizeof line, file) != NULL && strcmp(line, expected) == 0;
    fclose(file);
    if (same) {
        note_present(name);
    }
    return same;
}

unsigned long texlive_generation(void) {
    return g.generation;
}

void texlive_threads_stop(void) {
    fetch_quiet(g.fetcher);
}

void texlive_set_progress(TexliveProgress progress, void *context) {
    g.progress = progress;
    g.progress_context = context;
}

/* ---- checking an archive's names ---- */

/* A relative path without "." or ".." components, empty components, backslashes or control characters. */
static bool safe_relative(const char *path) {
    if (path[0] == 0 || path[0] == '/' || strlen(path) > 1024) {
        return false;
    }
    const char *p = path;
    while (*p != 0) {
        const char *end = strchr(p, '/');
        size_t length = strlen(p);
        if (end != NULL) {
            length = (size_t)(end - p);
        }
        if (length == 0) {
            return false;
        }
        if ((length == 1 && p[0] == '.') || (length == 2 && p[0] == '.' && p[1] == '.')) {
            return false;
        }
        for (size_t i = 0; i < length; ++i) {
            unsigned char ch = (unsigned char)p[i];
            if (ch < 0x20 || ch == 0x7f || ch == '\\') {
                return false;
            }
        }
        p += length;
        if (*p == '/') {
            p += 1;
            if (*p == 0) {
                return false;
            }
        }
    }
    return true;
}

/* Whether a link at `rel` (under the snapshot) to `target` points inside texmf-dist. The target is read lexically, which is how the
 * system reads it only when every directory it climbs out of with ".." is a real directory: so ".." may only come first, where it
 * climbs the link's own directories (which no_link_above keeps real), and never after a name, which may be a link to anywhere
 * ("p/../.." climbs from where p leads). The names after the ".."s may be links, each of which points inside texmf-dist in turn. */
static bool link_inside(const char *rel, const char *target) {
    if (target[0] == 0 || target[0] == '/' || strlen(rel) + strlen(target) > 2048) {
        return false;
    }
    char resolved[4096];
    size_t rel_length = strlen(rel);            /* (at most 2,048 bytes: checked above) */
    memcpy(resolved, rel, rel_length + 1);
    char *slash = strrchr(resolved, '/');
    if (slash == NULL) {
        return false;
    }
    *slash = 0;                             /* the link's directory */
    const char *p = target;
    bool named = false;                     /* a name came before */
    while (*p != 0) {
        const char *end = strchr(p, '/');
        size_t length = strlen(p);
        if (end != NULL) {
            length = (size_t)(end - p);
        }
        if (length == 0 || (length == 1 && p[0] == '.')) {
            return false;                   /* (an empty or "." component: no link of TeX Live's is written so) */
        } else if (length == 2 && p[0] == '.' && p[1] == '.') {
            if (named) {
                return false;               /* ".." after a name climbs from wherever that name leads */
            }
            char *up = strrchr(resolved, '/');
            if (up == NULL) {
                return false;               /* above the snapshot */
            }
            *up = 0;
        } else {
            size_t used = strlen(resolved);
            if (used + 1 + length + 1 > sizeof resolved) {
                return false;
            }
            resolved[used] = '/';
            memcpy(resolved + used + 1, p, length);
            resolved[used + 1 + length] = 0;
            named = true;
        }
        p += length;
        if (*p == '/') {
            p += 1;
            if (*p == 0) {
                return false;               /* (a slash at the end) */
            }
        }
    }
    return starts_with(resolved, "texmf-dist/");
}

/* Whether every directory above `rel` that exists under `root` is a real directory, not a link: a member is never written through a
 * link, which would put it wherever the link leads. (The directories that do not exist yet are made by make_parent, real.) False
 * with `why` otherwise. */
static bool no_link_above(const char *root, const char *rel, char *why, size_t why_size) {
    char *path = join(root, rel);
    size_t start = strlen(root) + 1;
    bool ok = true;
    for (size_t i = start; path[i] != 0; ++i) {
        if (path[i] != '/') {
            continue;
        }
        path[i] = 0;
        struct stat st;
        int got = lstat(path, &st);
        int error = errno;
        if (got != 0) {
            if (error == ENOENT) {
                break;                      /* (nor anything below it) */
            }
            snprintf(why, why_size, "cannot look at %.300s: %s", path, strerror(error));
            ok = false;
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            snprintf(why, why_size, "%.300s, under the link %.300s", rel, path + start);
            ok = false;
            break;
        }
        path[i] = '/';
    }
    free(path);
    return ok;
}

/* ---- extracting an archive ---- */

typedef struct {
    const Package *package;
    const char *staging;            /* where the package's files go before they are published */
    const char **expected;          /* the package's files under texmf-dist (suffixes), sorted */
    size_t nexpected;
    bool *seen;
    char **files;                   /* the tree paths ("texmf-dist/...") extracted */
    size_t nfiles;
    size_t files_capacity;
} Extract;

static int compare_strings(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* The tree path a member's name stands for (written into `out`): 1 when the member is one of the package's files under
 * texmf-dist, 0 when it is skipped (TeX Live's own records, files outside texmf-dist, a file another package is taken from), -1
 * with `why` when it is not allowed. */
static int member_path(Extract *x, const char *name, char *out, size_t out_size, char *why, size_t why_size) {
    const Package *p = x->package;
    while (name[0] == '.' && name[1] == '/') {
        name += 2;
    }
    size_t length = strlen(name);
    char trimmed[4200];
    if (length >= sizeof trimmed) {
        snprintf(why, why_size, "the archive of %s holds a name longer than %zu bytes", p->name, sizeof trimmed - 1);
        return -1;
    }
    memcpy(trimmed, name, length + 1);
    while (length > 0 && trimmed[length - 1] == '/') {
        trimmed[length - 1] = 0;            /* (a directory's name may end with a slash) */
        length -= 1;
    }
    if (!safe_relative(trimmed)) {
        snprintf(why, why_size, "the archive of %s holds the unsafe name \"%.200s\"", p->name, name);
        return -1;
    }
    if (starts_with(trimmed, "tlpkg/")) {
        return 0;
    }
    if (p->relocated) {
        snprintf(out, out_size, "texmf-dist/%s", trimmed);
    } else {
        snprintf(out, out_size, "%s", trimmed);
    }
    if (!starts_with(out, "texmf-dist/")) {
        for (size_t i = 0; i < p->nrunfiles; ++i) {
            if (strcmp(p->runfiles[i], out) == 0) {
                return 0;                   /* a file of the package outside texmf-dist: nothing reads it */
            }
        }
        snprintf(why, why_size, "the archive of %s holds %.200s, which the catalogue does not list", p->name, out);
        return -1;
    }
    return 1;
}

static int sink_begin(void *context, const TarMember *member, int *fd, char *why, size_t why_size) {
    Extract *x = context;
    const Package *p = x->package;
    char rel[4300];
    int kind = member_path(x, member->name, rel, sizeof rel, why, why_size);
    if (kind <= 0) {
        return kind;
    }
    if (member->kind == TAR_DIRECTORY) {
        return 0;                           /* (directories are made for the files in them) */
    }
    const char *suffix = rel + 11;
    const char **found = bsearch(&suffix, x->expected, x->nexpected, sizeof *x->expected, compare_strings);
    if (found == NULL) {
        snprintf(why, why_size, "the archive of %s holds %.200s, which the catalogue does not list among its files", p->name, rel);
        return -1;
    }
    x->seen[found - x->expected] = true;
    const char *owner = duplicate_owner(g.catalogue, suffix);
    if (owner != NULL && strcmp(owner, p->name) != 0) {
        return 0;                           /* the file is taken from `owner` */
    }
    char inner[WHY_MAX];
    if (!no_link_above(x->staging, rel, inner, sizeof inner)) {
        snprintf(why, why_size, "the archive of %s holds %.900s", p->name, inner);
        return -1;
    }
    char *target = join(x->staging, rel);
    if (!make_parent(target, why, why_size)) {
        free(target);
        return -1;
    }
    int result = 0;
    if (member->kind == TAR_FILE) {
        mode_t mode = 0644;
        if (member->mode & 0111) {
            mode = 0755;
        }
        *fd = open(target, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
        if (*fd < 0) {
            snprintf(why, why_size, "cannot create %.300s: %s", target, strerror(errno));
            free(target);
            return -1;
        }
        result = 1;
    } else if (member->kind == TAR_SYMLINK) {
        if (!link_inside(rel, member->link)) {
            snprintf(why, why_size, "the archive of %s holds a link %.200s to %.200s, outside texmf-dist", p->name, rel, member->link);
            free(target);
            return -1;
        }
        if (symlink(member->link, target) != 0) {
            snprintf(why, why_size, "cannot make the link %.300s: %s", target, strerror(errno));
            free(target);
            return -1;
        }
    } else {
        /* a hard link to a member extracted before it */
        char other[4300];
        int other_kind = member_path(x, member->link, other, sizeof other, why, why_size);
        if (other_kind <= 0) {
            if (other_kind == 0) {
                snprintf(why, why_size, "the archive of %s holds a hard link %.200s to %.200s, outside its files", p->name, rel, member->link);
            }
            free(target);
            return -1;
        }
        if (!no_link_above(x->staging, other, inner, sizeof inner)) {
            snprintf(why, why_size, "the archive of %s holds a hard link %.200s to %.700s", p->name, rel, inner);
            free(target);
            return -1;
        }
        char *source = join(x->staging, other);
        /* only to a file: a hard link to a symbolic link is that link again in another directory, where its target means another
         * place (and link() does not follow it) */
        struct stat st;
        bool regular = false;
        if (lstat(source, &st) == 0) {
            regular = S_ISREG(st.st_mode);
        } else if (errno != ENOENT) {
            snprintf(why, why_size, "cannot look at %.300s: %s", source, strerror(errno));
            free(source);
            free(target);
            return -1;
        }
        if (!regular) {
            snprintf(why, why_size, "the archive of %s holds a hard link %.200s to %.200s, which is not a file extracted before it", p->name,
                     rel, other);
            free(source);
            free(target);
            return -1;
        }
        if (link(source, target) != 0) {
            snprintf(why, why_size, "cannot make the hard link %.300s: %s", target, strerror(errno));
            free(source);
            free(target);
            return -1;
        }
        free(source);
    }
    free(target);
    x->files = xgrow(x->files, &x->files_capacity, x->nfiles + 1, sizeof *x->files, 64);
    x->files[x->nfiles] = xstrdup(rel);
    x->nfiles += 1;
    return result;
}

static bool sink_end(void *context, const TarMember *member, int fd, bool ok, char *why, size_t why_size) {
    (void)context;
    bool good = ok;
    if (good) {
        struct timespec times[2];
        times[0].tv_sec = (time_t)member->mtime;
        times[0].tv_nsec = 0;
        times[1] = times[0];
        if (futimens(fd, times) != 0) {
            snprintf(why, why_size, "cannot set the time of %.300s: %s", member->name, strerror(errno));
            good = false;
        }
    }
    if (close(fd) != 0 && good) {
        snprintf(why, why_size, "cannot write %.300s: %s", member->name, strerror(errno));
        good = false;
    }
    return good;
}

/* Extracts the checked archive `archive` of `p` into `staging`; *x receives the files. */
static bool extract_package(const Package *p, const char *archive, const char *staging, Extract *x, char *why, size_t why_size) {
    memset(x, 0, sizeof *x);
    x->package = p;
    x->staging = staging;
    x->expected = xmalloc((p->nrunfiles + 1) * sizeof *x->expected);
    for (size_t i = 0; i < p->nrunfiles; ++i) {
        const char *suffix = texmf_suffix(p->runfiles[i]);
        if (suffix != NULL) {
            x->expected[x->nexpected] = suffix;
            x->nexpected += 1;
        }
    }
    qsort(x->expected, x->nexpected, sizeof *x->expected, compare_strings);
    x->seen = xcalloc(x->nexpected + 1, sizeof *x->seen);
    TarSink sink;
    sink.begin = sink_begin;
    sink.end = sink_end;
    sink.context = x;
    uint64_t limit = p->container_size * EXTRACT_RATIO + EXTRACT_SLACK;
    char inner[WHY_MAX];
    inner[0] = 0;
    if (!tarxz_read(archive, limit, &sink, inner, sizeof inner)) {
        snprintf(why, why_size, "the archive of %.100s: %.800s", p->name, inner);
        return false;
    }
    for (size_t i = 0; i < x->nexpected; ++i) {
        if (!x->seen[i]) {
            snprintf(why, why_size, "the archive of %s lacks texmf-dist/%.200s, which the catalogue lists", p->name, x->expected[i]);
            return false;
        }
    }
    return true;
}

static void extract_free(Extract *x) {
    for (size_t i = 0; i < x->nfiles; ++i) {
        free(x->files[i]);
    }
    free(x->files);
    free(x->expected);
    free(x->seen);
}

/* ---- the generated files ---- */

/* The package that has the file `suffix` under texmf-dist (the one it is taken from), or NULL. */
static const Package *file_package(const char *suffix) {
    const Catalogue *c = g.catalogue;
    const char *owner = duplicate_owner(c, suffix);
    if (owner != NULL) {
        return find_package(c, owner);
    }
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nrunfiles; ++k) {
            const char *s = texmf_suffix(p->runfiles[k]);
            if (s != NULL && strcmp(s, suffix) == 0) {
                return p;
            }
        }
    }
    return NULL;
}

/* kpsewhich --format=map looks in fonts/map/pdftex, then in fonts/map/dvips, then in the rest of fonts/map. */
static int map_order(const char *suffix) {
    if (starts_with(suffix, "fonts/map/pdftex/")) {
        return 0;
    }
    if (starts_with(suffix, "fonts/map/dvips/")) {
        return 1;
    }
    return 2;
}

/* The map file `name` among the files of the packages for which `allowed(package)` holds: its path under texmf-dist and its package,
 * the first in kpsewhich's order. False when none has it. */
static bool find_map_file(const char *name, bool (*allowed)(const Package *), const char **suffix_out, const Package **package_out) {
    const Catalogue *c = g.catalogue;
    size_t name_length = strlen(name);
    const char *best = NULL;
    const Package *best_package = NULL;
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p) || !allowed(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nrunfiles; ++k) {
            const char *s = texmf_suffix(p->runfiles[k]);
            if (s == NULL || !starts_with(s, "fonts/map/")) {
                continue;
            }
            size_t length = strlen(s);
            if (length <= name_length || s[length - name_length - 1] != '/' || strcmp(s + length - name_length, name) != 0) {
                continue;
            }
            bool better = best == NULL;
            if (!better) {
                int a = map_order(s);
                int b = map_order(best);
                better = a < b || (a == b && strcmp(s, best) < 0);
            }
            if (better) {
                best = s;
                best_package = p;
            }
        }
    }
    *suffix_out = best;
    *package_out = best_package;
    return best != NULL;
}

static bool any_package(const Package *p) {
    (void)p;
    return true;
}

/* A map file's name in an "execute addMap NAME" or "execute addMixedMap NAME" line, with its kind; NULL for another line. */
static const char *map_execute(const char *execute, bool *mixed, char *name, size_t size) {
    const char *rest = NULL;
    if (starts_with(execute, "addMap ") || starts_with(execute, "addMap\t")) {
        rest = execute + 6;
        *mixed = false;
    } else if (starts_with(execute, "addMixedMap ") || starts_with(execute, "addMixedMap\t")) {
        rest = execute + 11;
        *mixed = true;
    } else {
        return NULL;
    }
    while (*rest == ' ' || *rest == '\t') {
        rest += 1;
    }
    size_t length = 0;
    while (rest[length] != 0 && rest[length] != ' ' && rest[length] != '\t') {
        length += 1;
    }
    if (length == 0 || length >= size) {
        return NULL;
    }
    memcpy(name, rest, length);
    name[length] = 0;
    return name;
}

/* -- pdftex.map, as updmap makes it (updmap.pl: read_map_files, getFonts, normalizeLines) -- */

typedef struct {
    char *font;
    char *rest;                     /* the rest of the line after the font's name and the blanks after it */
    size_t position;                /* its place in the file */
} MapLine;

typedef struct {
    char name[256];
    bool mixed;
    bool builtin;                   /* ps2pk35.map, which every pdftex.map begins with */
    MapLine *lines;                 /* sorted by font, one per font (the last of the file) */
    size_t count;
} MapFile;

static bool perl_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int compare_map_lines(const void *a, const void *b) {
    const MapLine *x = a;
    const MapLine *y = b;
    return strcmp(x->font, y->font);
}

static int compare_map_positions(const void *a, const void *b) {
    const MapLine *x = a;
    const MapLine *y = b;
    int c = strcmp(x->font, y->font);
    if (c != 0) {
        return c;
    }
    if (x->position < y->position) {
        return -1;
    }
    if (x->position > y->position) {
        return 1;
    }
    return 0;
}

/* Reads a map file as updmap does: lines that are blank or begin (after blanks) with % or # are left out, the rest split at the
 * first run of blanks into the font and the rest; of a font's lines the last counts. */
static bool read_map_file(MapFile *m, const char *path, char *why, size_t why_size) {
    StrBuf text = {0};
    if (!read_whole(path, &text, why, why_size)) {
        return false;
    }
    strbuf_append(&text, 0);
    char *p = (char *)text.data;
    size_t capacity = 0;
    size_t order = 0;
    MapLine *all = NULL;
    while (*p != 0) {
        char *end = strchr(p, '\n');
        char *next = NULL;
        if (end != NULL) {
            *end = 0;
            next = end + 1;
        } else {
            next = p + strlen(p);
        }
        char *q = p;
        while (perl_space((unsigned char)*q)) {
            q += 1;
        }
        if (*q != 0 && *q != '%' && *q != '#') {
            char *font_end = q;
            while (*font_end != 0 && !perl_space((unsigned char)*font_end)) {
                font_end += 1;
            }
            char *rest = font_end;
            if (*rest != 0) {
                *rest = 0;
                rest += 1;
                while (perl_space((unsigned char)*rest)) {
                    rest += 1;
                }
            }
            all = xgrow(all, &capacity, order + 1, sizeof *all, 256);
            all[order].font = xstrdup(q);
            all[order].rest = xstrdup(rest);
            all[order].position = order;
            order += 1;
        }
        p = next;
    }
    strbuf_free(&text);
    /* keep the last line of each font: sort by font and position, then take each run's last */
    if (order > 0) {
        qsort(all, order, sizeof *all, compare_map_positions);
    }
    m->lines = xmalloc((order + 1) * sizeof *m->lines);
    m->count = 0;
    for (size_t i = 0; i < order; ++i) {
        bool last_of_font = i + 1 == order || strcmp(all[i].font, all[i + 1].font) != 0;
        if (last_of_font) {
            m->lines[m->count] = all[i];
            m->count += 1;
        } else {
            free(all[i].font);
            free(all[i].rest);
        }
    }
    free(all);
    return true;
}

static void map_file_free(MapFile *m) {
    for (size_t i = 0; i < m->count; ++i) {
        free(m->lines[i].font);
        free(m->lines[i].rest);
    }
    free(m->lines);
}

static const MapLine *map_find(const MapFile *m, const char *font) {
    MapLine key;
    key.font = (char *)font;
    key.rest = NULL;
    return bsearch(&key, m->lines, m->count, sizeof *m->lines, compare_map_lines);
}

/* updmap's normalizeLines on one line: runs of blanks become one space, a blank line is dropped (false), one blank at the end is
 * removed, and blanks around a double quote become one space each side. */
static bool normalize_line(const char *line, StrBuf *out) {
    StrBuf first = {0};
    bool in_blank = false;
    for (const char *p = line; *p != 0; ++p) {
        if (perl_space((unsigned char)*p)) {
            if (!in_blank) {
                strbuf_append(&first, ' ');
            }
            in_blank = true;
        } else {
            strbuf_append(&first, (uint8_t)*p);
            in_blank = false;
        }
    }
    if (first.length == 0 || (first.length == 1 && first.data[0] == ' ')) {
        strbuf_free(&first);
        return false;
    }
    if (first.data[first.length - 1] == ' ') {
        first.length -= 1;
    }
    out->length = 0;
    size_t i = 0;
    while (i < first.length) {
        /* \s*"\s* -> ' " ' */
        size_t j = i;
        while (j < first.length && first.data[j] == ' ') {
            j += 1;
        }
        if (j < first.length && first.data[j] == '"') {
            strbuf_append_text(out, " \" ");
            j += 1;
            while (j < first.length && first.data[j] == ' ') {
                j += 1;
            }
            i = j;
            continue;
        }
        strbuf_append(out, first.data[i]);
        i += 1;
    }
    strbuf_append(out, 0);
    out->length -= 1;
    strbuf_free(&first);
    return true;
}

/* A set of lines already written (normalizeLines writes each line once). */
typedef struct {
    char **slots;
    size_t capacity;
    size_t count;
} LineSet;

static bool line_set_add(LineSet *set, const char *line) {
    if (set->count * 2 >= set->capacity) {
        size_t capacity = 1024;
        if (set->capacity > 0) {
            capacity = set->capacity * 2;
        }
        char **slots = xcalloc(capacity, sizeof *slots);
        for (size_t i = 0; i < set->capacity; ++i) {
            if (set->slots[i] == NULL) {
                continue;
            }
            size_t h = (size_t)fnv1a64(FNV1A64_START, (const uint8_t *)set->slots[i], strlen(set->slots[i])) & (capacity - 1);
            while (slots[h] != NULL) {
                h = (h + 1) & (capacity - 1);
            }
            slots[h] = set->slots[i];
        }
        free(set->slots);
        set->slots = slots;
        set->capacity = capacity;
    }
    size_t h = (size_t)fnv1a64(FNV1A64_START, (const uint8_t *)line, strlen(line)) & (set->capacity - 1);
    while (set->slots[h] != NULL) {
        if (strcmp(set->slots[h], line) == 0) {
            return false;
        }
        h = (h + 1) & (set->capacity - 1);
    }
    set->slots[h] = xstrdup(line);
    set->count += 1;
    return true;
}

static void line_set_free(LineSet *set) {
    for (size_t i = 0; i < set->capacity; ++i) {
        free(set->slots[i]);
    }
    free(set->slots);
}

static void emit_line(StrBuf *out, LineSet *seen, const char *line) {
    StrBuf normal = {0};
    if (normalize_line(line, &normal)) {
        if (line_set_add(seen, (const char *)normal.data)) {
            strbuf_append_bytes(out, normal.data, normal.length);
            strbuf_append(out, '\n');
        }
    }
    strbuf_free(&normal);
}

/* The packages pdftex.map is made from: those installed, and those of the install being finished. */
static const char **map_batch;
static size_t map_batch_count;

static bool installed_or_batch(const Package *p) {
    for (size_t i = 0; i < map_batch_count; ++i) {
        if (strcmp(map_batch[i], p->name) == 0) {
            return true;
        }
    }
    char *path = manifest_path(p->name);
    bool there = exists(path);
    free(path);
    return there;
}

static int compare_map_files(const void *a, const void *b) {
    const MapFile *x = a;
    const MapFile *y = b;
    return strcmp(x->name, y->name);
}

/* Makes pdftex.map from the map files of the packages installed (and those of `batch`), as updmap makes it from all of them:
 * ps2pk35.map's lines first, all of them; then the MixedMap files and the Map files, each in the order of their names, each with its
 * fonts sorted and with the fonts whose line it gives (a font's line comes from the first such file by name that has it, ps2pk35.map
 * giving way to any); every line normalized, and written once. Called with the snapshot's lock held. */
static bool write_pdftex_map(const char **batch, size_t batch_count, char *why, size_t why_size) {
    map_batch = batch;
    map_batch_count = batch_count;
    const Catalogue *c = g.catalogue;
    MapFile *files = NULL;
    size_t count = 0;
    size_t capacity = 0;
    bool ok = true;
    /* the map files the installed packages add, by name */
    for (size_t i = 0; ok && i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p) || !installed_or_batch(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nexecutes; ++k) {
            bool mixed = false;
            char name[256];
            if (map_execute(p->executes[k], &mixed, name, sizeof name) == NULL) {
                continue;
            }
            bool known = false;
            for (size_t j = 0; j < count; ++j) {
                if (strcmp(files[j].name, name) == 0) {
                    known = true;
                }
            }
            if (known) {
                continue;
            }
            files = xgrow(files, &capacity, count + 1, sizeof *files, 32);
            memset(&files[count], 0, sizeof files[count]);
            snprintf(files[count].name, sizeof files[count].name, "%s", name);
            files[count].mixed = mixed;
            count += 1;
        }
    }
    if (count > 0) {
        qsort(files, count, sizeof *files, compare_map_files);
    }
    MapFile builtin;
    memset(&builtin, 0, sizeof builtin);
    snprintf(builtin.name, sizeof builtin.name, "ps2pk35.map");
    builtin.builtin = true;
    bool have_builtin = false;
    {
        const char *suffix = NULL;
        const Package *owner = NULL;
        if (find_map_file("ps2pk35.map", installed_or_batch, &suffix, &owner)) {
            char *rel = join("texmf-dist", suffix);
            char *path = join(g.snapshot, rel);
            ok = read_map_file(&builtin, path, why, why_size);
            have_builtin = ok;
            free(path);
            free(rel);
        }
    }
    for (size_t i = 0; ok && i < count; ++i) {
        const char *suffix = NULL;
        const Package *owner = NULL;
        if (!find_map_file(files[i].name, installed_or_batch, &suffix, &owner)) {
            continue;                       /* (updmap leaves out a map file it cannot find; its package is not installed) */
        }
        char *rel = join("texmf-dist", suffix);
        char *path = join(g.snapshot, rel);
        ok = read_map_file(&files[i], path, why, why_size);
        free(path);
        free(rel);
    }
    StrBuf out = {0};
    LineSet seen = {0};
    if (ok) {
        strbuf_printf(&out, "%% pdftex.map of the TeX Live snapshot %s, made by NuTeX from the map files of the packages installed,\n"
                      "%% as updmap makes it from all of them. Do not change this file: it is made again when a package is installed.\n",
                      g.snapshot_id);
        StrBuf line = {0};
        if (have_builtin) {
            emit_line(&out, &seen, "% ps2pk35.map");
            for (size_t k = 0; k < builtin.count; ++k) {
                line.length = 0;
                strbuf_printf(&line, "%s %s", builtin.lines[k].font, builtin.lines[k].rest);
                strbuf_append(&line, 0);
                emit_line(&out, &seen, (const char *)line.data);
            }
        }
        for (int pass = 0; pass < 2; ++pass) {
            bool want_mixed = pass == 0;
            for (size_t i = 0; i < count; ++i) {
                const MapFile *m = &files[i];
                if (m->mixed != want_mixed || m->lines == NULL) {
                    continue;
                }
                line.length = 0;
                strbuf_printf(&line, "%% %s", m->name);
                strbuf_append(&line, 0);
                emit_line(&out, &seen, (const char *)line.data);
                for (size_t k = 0; k < m->count; ++k) {
                    /* the font's line is this file's when no file before it by name has the font */
                    bool first = true;
                    for (size_t j = 0; j < i && first; ++j) {
                        if (files[j].lines != NULL && map_find(&files[j], m->lines[k].font) != NULL) {
                            first = false;
                        }
                    }
                    if (!first) {
                        continue;
                    }
                    line.length = 0;
                    strbuf_printf(&line, "%s %s", m->lines[k].font, m->lines[k].rest);
                    strbuf_append(&line, 0);
                    emit_line(&out, &seen, (const char *)line.data);
                }
            }
        }
        strbuf_free(&line);
        char *path = join(g.snapshot, GENERATED_PATH[GENERATED_PDFTEX_MAP]);
        ok = write_whole(path, &out, why, why_size);
        free(path);
    }
    line_set_free(&seen);
    strbuf_free(&out);
    map_file_free(&builtin);
    for (size_t i = 0; i < count; ++i) {
        map_file_free(&files[i]);
    }
    free(files);
    map_batch = NULL;
    map_batch_count = 0;
    return ok;
}

/* ---- installing ---- */

/* Adds `p` and what it needs to `list` (packages not yet installed, each once). */
static void add_closure(const Package *p, const Package ***list, size_t *count, size_t *capacity, bool *visited) {
    const Catalogue *c = g.catalogue;
    size_t index = (size_t)(p - c->packages);
    if (visited[index]) {
        return;
    }
    visited[index] = true;
    if (package_installed(p->name)) {
        return;
    }
    if (installable(p)) {
        *list = xgrow((void *)*list, capacity, *count + 1, sizeof **list, 16);
        (*list)[*count] = p;
        *count += 1;
    }
    for (size_t i = 0; i < p->ndepends; ++i) {
        const char *d = p->depends[i];
        size_t length = strlen(d);
        if (length > 5 && strcmp(d + length - 5, ".ARCH") == 0) {
            continue;                       /* a binary of a platform: NuTeX runs no program */
        }
        const Package *dep = find_package(c, d);
        if (dep != NULL) {
            add_closure(dep, list, count, capacity, visited);
        }
        /* (a dependency the catalogue does not have is missing from a full installation as well) */
    }
    for (size_t i = 0; i < p->nexecutes; ++i) {
        bool mixed = false;
        char name[256];
        if (map_execute(p->executes[i], &mixed, name, sizeof name) == NULL) {
            continue;
        }
        const char *suffix = NULL;
        const Package *owner = NULL;
        if (find_map_file(name, any_package, &suffix, &owner) && owner != p) {
            add_closure(owner, list, count, capacity, visited);
        }
    }
}

/* Whether installing `p` changes pdftex.map: it adds map files, or has files under fonts/map. */
static bool touches_maps(const Package *p) {
    for (size_t i = 0; i < p->nexecutes; ++i) {
        if (starts_with(p->executes[i], "addMap") || starts_with(p->executes[i], "addMixedMap")) {
            return true;
        }
    }
    for (size_t i = 0; i < p->nrunfiles; ++i) {
        const char *s = texmf_suffix(p->runfiles[i]);
        if (s != NULL && starts_with(s, "fonts/map/")) {
            return true;
        }
    }
    return false;
}

static bool publish_files(const Extract *x, char *why, size_t why_size) {
    for (size_t i = 0; i < x->nfiles; ++i) {
        char *source = join(x->staging, x->files[i]);
        char *target = join(g.snapshot, x->files[i]);
        bool ok = no_link_above(g.snapshot, x->files[i], why, why_size);  /* (a link another package put in the tree) */
        if (ok) {
            ok = make_parent(target, why, why_size);
        }
        if (ok && rename(source, target) != 0) {
            snprintf(why, why_size, "cannot move %.300s to %.300s: %s", source, target, strerror(errno));
            ok = false;
        }
        free(source);
        free(target);
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool write_manifest(const Package *p, const Extract *x, char *why, size_t why_size) {
    StrBuf text = {0};
    char head[512];
    manifest_head(p->name, head, sizeof head);
    strbuf_append_text(&text, head);
    strbuf_printf(&text, "revision %ld\nsize %llu\nsha512 %s\n", p->revision, (unsigned long long)p->container_size, p->container_sha512);
    for (size_t i = 0; i < x->nfiles; ++i) {
        strbuf_printf(&text, "file %s\n", x->files[i]);
    }
    char *path = manifest_path(p->name);
    bool ok = write_whole(path, &text, why, why_size);
    free(path);
    strbuf_free(&text);
    return ok;
}

static void say_fetch(const Package **list, size_t count) {
    uint64_t bytes = 0;
    StrBuf names = {0};
    for (size_t i = 0; i < count; ++i) {
        bytes += list[i]->container_size;
        if (i > 0) {
            strbuf_append(&names, ' ');
        }
        strbuf_append_text(&names, list[i]->name);
    }
    strbuf_append(&names, 0);
    const char *plural = "s";
    if (count == 1) {
        plural = "";
    }
    fprintf(stderr, "NuTeX: fetching %zu package%s of TeX Live (%llu KiB): %s\n", count, plural, (unsigned long long)((bytes + 1023) / 1024),
            (const char *)names.data);
    if (g.progress != NULL) {
        g.progress(g.progress_context, (const char *)names.data, bytes);
    }
    strbuf_free(&names);
}

/* One package of an install: its download, then its extraction, which starts as soon as the download ends while the others go on
 * (fetch_run's FetchDone). */
typedef struct {
    const Package *package;
    char *relative;                 /* "archive/NAME.tar.xz" under the repository */
    char *archive;                  /* where it is downloaded, in the staging directory */
    char *dir;                      /* where it is extracted, in the staging directory */
    Extract extract;
    bool extracted;
    char why[WHY_MAX];              /* why it failed (when not extracted) */
} Unpack;

typedef struct {
    Unpack *unpacks;
    FetchJob *jobs;
    const char *file;               /* the file that is wanted, for the messages */
} Batch;

/* Checks the download of one package against the pinned catalogue and extracts it. */
static void unpack_downloaded(void *context, FetchJob *job) {
    Batch *b = context;
    size_t i = (size_t)(job - b->jobs);
    Unpack *u = &b->unpacks[i];
    const Package *p = u->package;
    if (!job->ok && job->wrong_size) {
        snprintf(u->why, sizeof u->why, "cannot fetch %s: package %s: the archive from %s does not match the pinned catalogue (%s); the "
                 "mirror may have another revision than %ld: `nutex update` pins the current catalogue", b->file, p->name,
                 fetch_base(g.fetcher), job->why, p->revision);
        return;
    }
    if (!job->ok) {
        snprintf(u->why, sizeof u->why, "cannot fetch %s: package %s (revision %ld, %llu bytes): %s", b->file, p->name, p->revision,
                 (unsigned long long)p->container_size, job->why);
        return;
    }
    if (strcmp(job->sha512, p->container_sha512) != 0) {
        snprintf(u->why, sizeof u->why, "cannot fetch %s: package %s: the archive from %s does not match the pinned catalogue's checksum "
                 "(SHA-512 %.16s..., expected %.16s...); the mirror may have another revision than %ld: `nutex update` "
                 "pins the current catalogue", b->file, p->name, fetch_base(g.fetcher), job->sha512, p->container_sha512, p->revision);
        return;
    }
    char inner[WHY_MAX];
    if (!make_directories(u->dir, inner, sizeof inner)) {
        snprintf(u->why, sizeof u->why, "cannot install %.200s: %.800s", b->file, inner);
        return;
    }
    if (!extract_package(p, u->archive, u->dir, &u->extract, inner, sizeof inner)) {
        snprintf(u->why, sizeof u->why, "cannot install %.200s: %.800s", b->file, inner);
        return;
    }
    u->extracted = true;
    if (unlink(u->archive) != 0) {
        /* (the archive is removed with the staging directory below) */
    }
}

/* Installs `wanted` (packages of the catalogue) with what they need. `file` names the file that is wanted, for the messages. */
static bool install(const Package **wanted, size_t nwanted, const char *file, char *why, size_t why_size) {
    const Catalogue *c = g.catalogue;
    char *lock_path = join(g.snapshot, "lock");
    char inner[WHY_MAX];
    int lock = lock_file(lock_path, inner, sizeof inner);
    free(lock_path);
    if (lock < 0) {
        snprintf(why, why_size, "cannot fetch %s: %s", file, inner);
        return false;
    }
    bool *visited = xcalloc(c->count + 1, sizeof *visited);
    const Package **list = NULL;
    size_t count = 0;
    size_t capacity = 0;
    for (size_t i = 0; i < nwanted; ++i) {
        add_closure(wanted[i], &list, &count, &capacity, visited);
    }
    free(visited);
    if (count == 0) {
        unlock_file(lock);
        free(list);
        return true;                        /* another NuTeX installed them meanwhile */
    }
    const Package *first = wanted[0];
    if (offline_https(g.repository)) {
        StrBuf names = {0};
        for (size_t i = 0; i < count; ++i) {
            strbuf_printf(&names, " %s", list[i]->name);
        }
        strbuf_append(&names, 0);
        snprintf(why, why_size, "cannot fetch %s: package %s (with%s) is not installed, and NuTeX is offline (NUTEX_OFFLINE)", file,
                 first->name, (const char *)names.data);
        strbuf_free(&names);
        unlock_file(lock);
        free(list);
        return false;
    }
    if (g.fetcher == NULL) {
        g.fetcher = fetch_open(g.repository, g.offline, inner, sizeof inner);
        if (g.fetcher == NULL) {
            snprintf(why, why_size, "cannot fetch %s: package %s: %s", file, first->name, inner);
            unlock_file(lock);
            free(list);
            return false;
        }
    }
    say_fetch(list, count);
    char staging_name[64];
    snprintf(staging_name, sizeof staging_name, "staging/%ld", (long)getpid());
    char *staging = join(g.snapshot, staging_name);
    remove_tree(staging);
    bool ok = make_directories(staging, inner, sizeof inner);
    if (!ok) {
        snprintf(why, why_size, "cannot fetch %s: %s", file, inner);
    }
    Batch batch;
    batch.unpacks = xcalloc(count, sizeof *batch.unpacks);
    batch.jobs = xcalloc(count, sizeof *batch.jobs);
    batch.file = file;
    for (size_t i = 0; i < count; ++i) {
        Unpack *u = &batch.unpacks[i];
        const char *name = list[i]->name;
        size_t size = strlen(name) + 32;
        u->package = list[i];
        u->relative = xmalloc(size);
        snprintf(u->relative, size, "archive/%s.tar.xz", name);
        size_t path_size = strlen(staging) + size;
        u->archive = xmalloc(path_size);
        snprintf(u->archive, path_size, "%s/%s.tar.xz", staging, name);
        u->dir = xmalloc(path_size);
        snprintf(u->dir, path_size, "%s/%s.d", staging, name);
        batch.jobs[i].relative = u->relative;
        batch.jobs[i].path = u->archive;
        batch.jobs[i].max_bytes = list[i]->container_size;
        batch.jobs[i].exact = true;
    }
    if (ok) {
        fetch_run(g.fetcher, batch.jobs, count, unpack_downloaded, &batch);
        for (size_t i = 0; ok && i < count; ++i) {
            if (!batch.unpacks[i].extracted) {
                snprintf(why, why_size, "%s", batch.unpacks[i].why);
                ok = false;
            }
        }
    }
    bool maps = false;
    for (size_t i = 0; ok && i < count; ++i) {
        ok = publish_files(&batch.unpacks[i].extract, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "cannot install %s: package %s: %s", file, list[i]->name, inner);
        }
        if (touches_maps(list[i])) {
            maps = true;
        }
    }
    if (ok && maps) {
        const char **names = xcalloc(count, sizeof *names);
        for (size_t i = 0; i < count; ++i) {
            names[i] = list[i]->name;
        }
        ok = write_pdftex_map(names, count, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "cannot install %s: making pdftex.map: %s", file, inner);
        }
        free(names);
    }
    for (size_t i = 0; ok && i < count; ++i) {
        ok = write_manifest(list[i], &batch.unpacks[i].extract, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "cannot install %s: package %s: %s", file, list[i]->name, inner);
        }
    }
    remove_tree(staging);
    unlock_file(lock);
    if (ok) {
        for (size_t i = 0; i < count; ++i) {
            note_present(list[i]->name);
        }
    }
    for (size_t i = 0; i < count; ++i) {
        Unpack *u = &batch.unpacks[i];
        extract_free(&u->extract);
        strbuf_free(&batch.jobs[i].memory);
        free(u->relative);
        free(u->archive);
        free(u->dir);
    }
    free(batch.unpacks);
    free(batch.jobs);
    free(staging);
    free(list);
    return ok;
}

static bool ensure_packages(const char **names, size_t count, const char *file, char *why, size_t why_size) {
    bool all_present = true;
    for (size_t i = 0; i < count; ++i) {
        if (!package_installed(names[i])) {
            all_present = false;
        }
    }
    if (all_present) {
        return true;
    }
    char inner[WHY_MAX];
    if (!catalogue_load(inner, sizeof inner)) {
        snprintf(why, why_size, "cannot fetch %s: the pinned catalogue: %s", file, inner);
        return false;
    }
    const Package **wanted = xcalloc(count + 1, sizeof *wanted);
    size_t nwanted = 0;
    for (size_t i = 0; i < count; ++i) {
        const Package *p = find_package(g.catalogue, names[i]);
        if (p == NULL) {
            snprintf(why, why_size, "cannot fetch %s: the pinned catalogue has no package %s", file, names[i]);
            free(wanted);
            return false;
        }
        wanted[nwanted] = p;
        nwanted += 1;
    }
    bool ok = install(wanted, nwanted, file, why, why_size);
    free(wanted);
    return ok;
}

/* -- language.dat and language.def (tlmgr's create_language_dat and create_language_def) -- */

/* The words of an AddHyphen line, as Perl's quotewords('\s+', 0, ...) splits it: blanks separate, double quotes group and go. */
static size_t split_words(const char *line, char words[][256], size_t max) {
    size_t count = 0;
    const char *p = line;
    while (*p != 0 && count < max) {
        while (*p == ' ' || *p == '\t') {
            p += 1;
        }
        if (*p == 0) {
            break;
        }
        size_t length = 0;
        bool quoted = false;
        while (*p != 0 && (quoted || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                quoted = !quoted;
            } else if (length + 1 < 256) {
                words[count][length] = *p;
                length += 1;
            }
            p += 1;
        }
        words[count][length] = 0;
        count += 1;
    }
    return count;
}

typedef struct {
    char name[256];
    char file[256];
    char lefthyphenmin[32];
    char righthyphenmin[32];
    char synonyms[1024];            /* comma separated */
    char databases[256];            /* comma separated; "dat,def,lua" when not given */
    char comment[256];
} Hyphen;

static bool parse_hyphen(const char *line, Hyphen *h) {
    memset(h, 0, sizeof *h);
    snprintf(h->databases, sizeof h->databases, "dat,def,lua");
    char words[32][256];
    size_t count = split_words(line, words, 32);
    for (size_t i = 0; i < count; ++i) {
        char *equals = strchr(words[i], '=');
        if (equals == NULL) {
            continue;
        }
        *equals = 0;
        const char *key = words[i];
        const char *value = equals + 1;
        if (strcmp(key, "name") == 0) {
            snprintf(h->name, sizeof h->name, "%s", value);
        } else if (strcmp(key, "file") == 0) {
            snprintf(h->file, sizeof h->file, "%s", value);
        } else if (strcmp(key, "lefthyphenmin") == 0) {
            snprintf(h->lefthyphenmin, sizeof h->lefthyphenmin, "%s", value);
        } else if (strcmp(key, "righthyphenmin") == 0) {
            snprintf(h->righthyphenmin, sizeof h->righthyphenmin, "%s", value);
        } else if (strcmp(key, "synonyms") == 0) {
            snprintf(h->synonyms, sizeof h->synonyms, "%s", value);
        } else if (strcmp(key, "databases") == 0) {
            snprintf(h->databases, sizeof h->databases, "%s", value);
        } else if (strcmp(key, "comment") == 0) {
            snprintf(h->comment, sizeof h->comment, "%s", value);
        }
    }
    return h->name[0] != 0 && h->file[0] != 0;
}

static bool in_list(const char *list, const char *word) {
    size_t length = strlen(word);
    const char *p = list;
    while (*p != 0) {
        const char *comma = strchr(p, ',');
        size_t n = strlen(p);
        if (comma != NULL) {
            n = (size_t)(comma - p);
        }
        if (n == length && strncmp(p, word, n) == 0) {
            return true;
        }
        p += n;
        if (*p == ',') {
            p += 1;
        }
    }
    return false;
}

/* Appends the lines of the AddHyphen executes of every package for database `db` ("dat" or "def"); the loader files named go to
 * *loaders (when not NULL). */
static void hyphen_lines(const char *db, StrBuf *out, char ***loaders, size_t *nloaders) {
    const Catalogue *c = g.catalogue;
    size_t capacity = 0;
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        bool first = true;
        for (size_t k = 0; k < p->nexecutes; ++k) {
            const char *e = p->executes[k];
            if (!starts_with(e, "AddHyphen")) {
                continue;
            }
            Hyphen h;
            if (!parse_hyphen(e + 9, &h) || !in_list(h.databases, db)) {
                continue;
            }
            if (first) {
                strbuf_printf(out, "%% from %s:\n", p->name);
                first = false;
            }
            if (h.comment[0] != 0) {
                strbuf_printf(out, "%% %s\n", h.comment);
            }
            if (strcmp(db, "dat") == 0) {
                strbuf_printf(out, "%s %s\n", h.name, h.file);
            } else {
                strbuf_printf(out, "\\addlanguage{%s}{%s}{}{%s}{%s}\n", h.name, h.file, h.lefthyphenmin, h.righthyphenmin);
            }
            const char *s = h.synonyms;
            while (*s != 0) {
                const char *comma = strchr(s, ',');
                size_t n = strlen(s);
                if (comma != NULL) {
                    n = (size_t)(comma - s);
                }
                if (n > 0) {
                    if (strcmp(db, "dat") == 0) {
                        strbuf_printf(out, "=%.*s\n", (int)n, s);
                    } else {
                        strbuf_printf(out, "\\addlanguage{%.*s}{%s}{}{%s}{%s}\n", (int)n, s, h.file, h.lefthyphenmin, h.righthyphenmin);
                    }
                }
                s += n;
                if (*s == ',') {
                    s += 1;
                }
            }
            if (loaders != NULL) {
                *loaders = xgrow(*loaders, &capacity, *nloaders + 1, sizeof **loaders, 64);
                (*loaders)[*nloaders] = xstrdup(h.file);
                *nloaders += 1;
            }
        }
    }
}

/* The packages of the files `names` under tex/ that lookups find (the first in the index's order): found[i] for names[i], NULL when
 * no package has it. One pass over the catalogue for all of them. */
static void tex_files_packages(const char *const *names, size_t count, const Package **found) {
    const Catalogue *c = g.catalogue;
    const char **sorted = xcalloc(count + 1, sizeof *sorted);
    for (size_t i = 0; i < count; ++i) {
        sorted[i] = names[i];
        found[i] = NULL;
    }
    if (count == 0) {
        free(sorted);
        return;
    }
    qsort(sorted, count, sizeof *sorted, compare_strings);
    size_t unique = 1;
    for (size_t i = 1; i < count; ++i) {
        if (strcmp(sorted[i], sorted[unique - 1]) != 0) {
            sorted[unique] = sorted[i];
            unique += 1;
        }
    }
    const Package **best = xcalloc(unique, sizeof *best);
    const char **best_suffix = xcalloc(unique, sizeof *best_suffix);
    int *best_rank = xcalloc(unique, sizeof *best_rank);
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        if (!installable(p)) {
            continue;
        }
        for (size_t k = 0; k < p->nrunfiles; ++k) {
            const char *s = texmf_suffix(p->runfiles[k]);
            if (s == NULL || !starts_with(s, "tex/")) {
                continue;
            }
            const char *base = strrchr(s, '/') + 1;
            const char **hit = bsearch(&base, sorted, unique, sizeof *sorted, compare_strings);
            if (hit == NULL) {
                continue;
            }
            int rank = tex_rank(s + 4);
            if (rank < 0) {
                continue;
            }
            size_t at = (size_t)(hit - sorted);
            if (best[at] == NULL || rank < best_rank[at] || (rank == best_rank[at] && strcmp(s, best_suffix[at]) < 0)) {
                best[at] = p;
                best_suffix[at] = s;
                best_rank[at] = rank;
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const char **hit = bsearch(&names[i], sorted, unique, sizeof *sorted, compare_strings);
        found[i] = best[hit - sorted];
    }
    free(best_rank);
    free(best_suffix);
    free(best);
    free(sorted);
}

/* Adds `name` to the set `names` (of *count) unless it is there. */
static void add_name(const char ***names, size_t *count, size_t *capacity, const char *name) {
    for (size_t i = 0; i < *count; ++i) {
        if (strcmp((*names)[i], name) == 0) {
            return;
        }
    }
    *names = xgrow((void *)*names, capacity, *count + 1, sizeof **names, 16);
    (*names)[*count] = name;
    *count += 1;
}

/* The packages of the files that load the hyphenation patterns of every language (the AddHyphen lines of the catalogue): a format
 * loads all of them, from language.dat. Added to `names`. */
static void language_packages(const char ***names, size_t *count, size_t *capacity) {
    StrBuf ignored = {0};
    char **loaders = NULL;
    size_t nloaders = 0;
    hyphen_lines("dat", &ignored, &loaders, &nloaders);
    strbuf_free(&ignored);
    const Package **found = xcalloc(nloaders + 1, sizeof *found);
    tex_files_packages((const char *const *)loaders, nloaders, found);
    for (size_t i = 0; i < nloaders; ++i) {
        if (found[i] != NULL) {
            add_name(names, count, capacity, found[i]->name);
        }
        /* (a loader no package has: the format build will say the file is missing, as on a full installation) */
        free(loaders[i]);
    }
    free(found);
    free(loaders);
}

static bool write_language_file(Generated which, char *why, size_t why_size) {
    bool dat = which == GENERATED_LANGUAGE_DAT;
    const char *header_suffix = "tex/generic/config/language.us.def";
    if (dat) {
        header_suffix = "tex/generic/config/language.us";
    }
    const Package *header_package = file_package(header_suffix);
    if (header_package == NULL) {
        snprintf(why, why_size, "the catalogue has no package with texmf-dist/%s", header_suffix);
        return false;
    }
    const char *names[1] = {header_package->name};
    if (!ensure_packages(names, 1, header_suffix, why, why_size)) {
        return false;
    }
    char *header_rel = join("texmf-dist", header_suffix);
    char *header_path = join(g.snapshot, header_rel);
    free(header_rel);
    StrBuf header = {0};
    bool ok = read_whole(header_path, &header, why, why_size);
    free(header_path);
    if (!ok) {
        return false;
    }
    StrBuf out = {0};
    if (dat) {
        strbuf_printf(&out, "%% Generated by NuTeX from the catalogue of TeX Live %s\n", g.snapshot_id);
        strbuf_append_bytes(&out, header.data, header.length);
        hyphen_lines("dat", &out, NULL, NULL);
    } else {
        strbuf_append_bytes(&out, header.data, header.length);
        hyphen_lines("def", &out, NULL, NULL);
        strbuf_append_text(&out, "%%% No changes may be made beyond this point.\n");
        strbuf_append_text(&out, "\n");
        strbuf_append_text(&out, "\\uselanguage {USenglish}             %%% This MUST be the last line of the file.\n");
    }
    strbuf_free(&header);
    /* the format loads every language: their packages are fetched together, before the file that names them exists */
    if (dat) {
        const char **packages = NULL;
        size_t npackages = 0;
        size_t capacity = 0;
        language_packages(&packages, &npackages, &capacity);
        if (npackages > 0) {
            ok = ensure_packages(packages, npackages, GENERATED_PATH[which], why, why_size);
        }
        free(packages);
    }
    if (ok) {
        char *lock_path = join(g.snapshot, "lock");
        char inner[WHY_MAX];
        int lock = lock_file(lock_path, inner, sizeof inner);
        free(lock_path);
        if (lock < 0) {
            snprintf(why, why_size, "%s", inner);
            ok = false;
        } else {
            char *path = join(g.snapshot, GENERATED_PATH[which]);
            ok = write_whole(path, &out, why, why_size);
            free(path);
            unlock_file(lock);
        }
    }
    strbuf_free(&out);
    return ok;
}

static bool ensure_generated(Generated which, char *why, size_t why_size) {
    if (g.generated_present[which]) {
        return true;
    }
    char *path = join(g.snapshot, GENERATED_PATH[which]);
    bool there = exists(path);
    free(path);
    if (there) {
        g.generated_present[which] = true;
        return true;
    }
    char inner[WHY_MAX];
    if (!catalogue_load(inner, sizeof inner)) {
        snprintf(why, why_size, "cannot make %s: the pinned catalogue: %s", GENERATED_PATH[which], inner);
        return false;
    }
    bool ok = true;
    if (which == GENERATED_PDFTEX_MAP) {
        char *lock_path = join(g.snapshot, "lock");
        int lock = lock_file(lock_path, inner, sizeof inner);
        free(lock_path);
        if (lock < 0) {
            snprintf(why, why_size, "cannot make pdftex.map: %s", inner);
            return false;
        }
        ok = write_pdftex_map(NULL, 0, inner, sizeof inner);
        unlock_file(lock);
        if (!ok) {
            snprintf(why, why_size, "cannot make pdftex.map: %s", inner);
        }
    } else {
        ok = write_language_file(which, inner, sizeof inner);
        if (!ok) {
            snprintf(why, why_size, "cannot make %s: %s", strrchr(GENERATED_PATH[which], '/') + 1, inner);
        }
    }
    if (ok) {
        g.generated_present[which] = true;
    }
    return ok;
}

/* -- what a format build needs -- */

/* The value of `key` in an execute line of the catalogue ("AddFormat name=pdflatex engine=pdftex options=\"...\" fmttriggers=a,b"),
 * as quotewords splits it: into `out` (set), false when the line has no such key. */
static bool execute_value(const char *execute, const char *key, StrBuf *out) {
    memset(out, 0, sizeof *out);
    size_t key_length = strlen(key);
    const char *p = execute;
    while (*p != 0) {
        while (*p == ' ' || *p == '\t') {
            p += 1;
        }
        if (*p == 0) {
            break;
        }
        StrBuf word = {0};
        bool quoted = false;
        while (*p != 0 && (quoted || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                quoted = !quoted;
            } else {
                strbuf_append(&word, (uint8_t)*p);
            }
            p += 1;
        }
        strbuf_append(&word, 0);
        const char *text = (const char *)word.data;
        if (strncmp(text, key, key_length) == 0 && text[key_length] == '=') {
            strbuf_append_text(out, text + key_length + 1);
            strbuf_append(out, 0);
            strbuf_free(&word);
            return true;
        }
        strbuf_free(&word);
    }
    return false;
}

/* The record of the packages a build of the format `format` read (CACHE/texlive/format-FORMAT.record): kept beside the snapshots,
 * so that a format built from a new snapshot fetches at once what the last build needed. */
static char *record_path(const char *format) {
    size_t size = strlen(g.root) + strlen(format) + 32;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/format-%s.record", g.root, format);
    return path;
}

#define RECORD_HEAD "nutex-format-record 1\n"
enum { RECORD_MAX = 1024 * 1024, RECORD_NAMES_MAX = 4096 };

/* The names in the record of `format` (each a new string), none when there is no record or it is not one. */
static void read_record(const char *format, char ***names, size_t *count) {
    *names = NULL;
    *count = 0;
    char *path = record_path(format);
    StrBuf text = {0};
    char why[WHY_MAX];
    bool ok = read_whole(path, &text, why, sizeof why);
    free(path);
    if (!ok) {
        return;                         /* (no record yet: the catalogue alone says what to fetch) */
    }
    size_t head = strlen(RECORD_HEAD);
    if (text.length > RECORD_MAX || text.length < head || memcmp(text.data, RECORD_HEAD, head) != 0) {
        strbuf_free(&text);
        return;                         /* (not a record of this form: written again after the build) */
    }
    size_t capacity = 0;
    size_t at = head;
    while (at < text.length && *count < RECORD_NAMES_MAX) {
        const uint8_t *line = text.data + at;
        const uint8_t *newline = memchr(line, '\n', text.length - at);
        if (newline == NULL) {
            break;                      /* (a record is written whole: a line without its end is not one) */
        }
        size_t length = (size_t)(newline - line);
        at += length + 1;
        if (length == 0 || length > 255 || memchr(line, '/', length) != NULL) {
            continue;
        }
        char *name = xmalloc(length + 1);
        memcpy(name, line, length);
        name[length] = 0;
        *names = xgrow(*names, &capacity, *count + 1, sizeof **names, 64);
        (*names)[*count] = name;
        *count += 1;
    }
    strbuf_free(&text);
}

static void note_used(const char *name) {
    if (!g.recording) {
        return;
    }
    for (size_t i = 0; i < g.nused; ++i) {
        if (strcmp(g.used[i], name) == 0) {
            return;
        }
    }
    g.used = xgrow(g.used, &g.used_capacity, g.nused + 1, sizeof *g.used, 64);
    g.used[g.nused] = xstrdup(name);
    g.nused += 1;
}

bool texlive_prefetch_format(const char *format, char *why, size_t why_size) {
    if (!g.prepared) {
        snprintf(why, why_size, "the TeX Live tree is not prepared");
        return false;
    }
    for (size_t i = 0; i < g.nused; ++i) {
        free(g.used[i]);
    }
    g.nused = 0;
    g.recording = true;
    char **recorded = NULL;
    size_t nrecorded = 0;
    read_record(format, &recorded, &nrecorded);
    bool all_present = nrecorded > 0;
    for (size_t i = 0; all_present && i < nrecorded; ++i) {
        if (!package_installed(recorded[i])) {
            all_present = false;
        }
    }
    if (all_present || offline_https(g.repository)) {
        /* (offline, a package that is missing is said when its file is read) */
        for (size_t i = 0; i < nrecorded; ++i) {
            free(recorded[i]);
        }
        free(recorded);
        return true;
    }
    char inner[WHY_MAX];
    char file[300];
    snprintf(file, sizeof file, "the %.200s format", format);
    if (!catalogue_load(inner, sizeof inner)) {
        snprintf(why, why_size, "cannot fetch %s: the pinned catalogue: %s", file, inner);
        for (size_t i = 0; i < nrecorded; ++i) {
            free(recorded[i]);
        }
        free(recorded);
        return false;
    }
    const Catalogue *c = g.catalogue;
    const char **names = NULL;
    size_t count = 0;
    size_t capacity = 0;
    for (size_t i = 0; i < nrecorded; ++i) {
        const Package *p = find_package(c, recorded[i]);
        if (p != NULL) {
            add_name(&names, &count, &capacity, p->name);
        }
        /* (a package of another catalogue that this one does not have: what the build needs instead is fetched as it is read) */
    }
    /* the catalogue's own account of the format: TeX Live rebuilds it when one of its "fmttriggers" changes, and it loads every
     * language when its patterns come from language.dat */
    bool languages = false;
    for (size_t i = 0; i < c->count; ++i) {
        const Package *p = &c->packages[i];
        for (size_t k = 0; k < p->nexecutes; ++k) {
            if (!starts_with(p->executes[k], "AddFormat ")) {
                continue;
            }
            StrBuf value = {0};
            bool named = execute_value(p->executes[k], "name", &value) && strcmp((const char *)value.data, format) == 0;
            strbuf_free(&value);
            if (!named) {
                continue;
            }
            if (execute_value(p->executes[k], "patterns", &value) && strcmp((const char *)value.data, "language.dat") == 0) {
                languages = true;
            }
            strbuf_free(&value);
            /* the engine's own package (pdftex, xetex) has the files the engine reads first (pdftexconfig.tex, ...) */
            if (execute_value(p->executes[k], "engine", &value)) {
                const Package *engine = find_package(c, (const char *)value.data);
                if (engine != NULL) {
                    add_name(&names, &count, &capacity, engine->name);
                }
            }
            strbuf_free(&value);
            if (execute_value(p->executes[k], "fmttriggers", &value)) {
                char *list = (char *)value.data;
                for (char *word = list; *word != 0;) {
                    char *comma = strchr(word, ',');
                    if (comma != NULL) {
                        *comma = 0;
                    }
                    const Package *trigger = find_package(c, word);
                    if (trigger != NULL) {
                        add_name(&names, &count, &capacity, trigger->name);
                    }
                    if (comma == NULL) {
                        break;
                    }
                    word = comma + 1;
                }
            }
            strbuf_free(&value);
        }
    }
    char ini[256];
    snprintf(ini, sizeof ini, "%.200s.ini", format);
    const char *ini_names[1] = {ini};
    const Package *ini_package = NULL;
    tex_files_packages(ini_names, 1, &ini_package);
    if (ini_package != NULL) {
        add_name(&names, &count, &capacity, ini_package->name);
    }
    if (languages) {
        const char *headers[2] = {"tex/generic/config/language.us", "tex/generic/config/language.us.def"};
        for (size_t i = 0; i < 2; ++i) {
            const Package *p = file_package(headers[i]);
            if (p != NULL) {
                add_name(&names, &count, &capacity, p->name);
            }
        }
        language_packages(&names, &count, &capacity);
    }
    bool ok = true;
    if (count > 0) {
        ok = ensure_packages(names, count, file, why, why_size);
    }
    free(names);
    for (size_t i = 0; i < nrecorded; ++i) {
        free(recorded[i]);
    }
    free(recorded);
    return ok;
}

void texlive_record_format(const char *format) {
    if (!g.prepared || !g.recording) {
        return;
    }
    g.recording = false;
    if (g.nused == 0) {
        return;
    }
    qsort(g.used, g.nused, sizeof *g.used, compare_names);
    StrBuf text = {0};
    strbuf_append_text(&text, RECORD_HEAD);
    for (size_t i = 0; i < g.nused; ++i) {
        strbuf_printf(&text, "%s\n", g.used[i]);
    }
    char *path = record_path(format);
    char why[WHY_MAX];
    if (!write_whole(path, &text, why, sizeof why)) {
        /* not an error: without a record the next format build is told what to fetch by the catalogue alone */
        fprintf(stderr, "NuTeX: cannot keep the record of the %s format: %s\n", format, why);
    }
    free(path);
    strbuf_free(&text);
}

bool texlive_ensure(const char *owner, const char *file, char *why, size_t why_size) {
    if (!g.prepared) {
        snprintf(why, why_size, "cannot read %s: the TeX Live tree is not prepared", file);
        return false;
    }
    if (owner[0] == '@') {
        for (int k = 0; k < 3; ++k) {
            if (strcmp(owner, GENERATED_OWNER[k]) == 0) {
                return ensure_generated((Generated)k, why, why_size);
            }
        }
        snprintf(why, why_size, "cannot read %s: the index names an unknown generated file %s", file, owner);
        return false;
    }
    note_used(owner);
    if (package_installed(owner)) {
        return true;
    }
    const char *names[1] = {owner};
    return ensure_packages(names, 1, file, why, why_size);
}

/* -- font maps -- */

static int compare_route(const void *a, const void *b) {
    const char *font = a;
    const TexliveRoute *route = b;
    return strcmp(font, route->font);
}

bool texlive_font_map(const char *font, const char *tfm_owner, char *why, size_t why_size) {
    if (!g.prepared) {
        snprintf(why, why_size, "the TeX Live tree is not prepared");
        return false;
    }
    const char *names[2];
    size_t count = 0;
    if (tfm_owner != NULL && tfm_owner[0] != '@') {
        names[count] = tfm_owner;
        count += 1;
    }
    const TexliveRoute *route = bsearch(font, TEXLIVE_ROUTES, sizeof TEXLIVE_ROUTES / sizeof TEXLIVE_ROUTES[0], sizeof TEXLIVE_ROUTES[0],
                                        compare_route);
    if (route != NULL) {
        names[count] = route->package;
        count += 1;
    }
    if (count == 0) {
        return true;
    }
    for (size_t i = 0; i < count; ++i) {
        note_used(names[i]);
    }
    char file[300];
    snprintf(file, sizeof file, "the pdftex.map line of %.200s", font);
    bool all_present = true;
    for (size_t i = 0; i < count; ++i) {
        if (!package_installed(names[i])) {
            all_present = false;
        }
    }
    if (all_present) {
        return true;
    }
    char inner[WHY_MAX];
    if (!catalogue_load(inner, sizeof inner)) {
        snprintf(why, why_size, "cannot fetch %s: the pinned catalogue: %s", file, inner);
        return false;
    }
    /* a route to a package this catalogue does not have (the table was made from another snapshot of 2026) is not followed: the
     * catalogue's own installation would not have that package either */
    const char *known[2];
    size_t nknown = 0;
    for (size_t i = 0; i < count; ++i) {
        if (find_package(g.catalogue, names[i]) != NULL) {
            known[nknown] = names[i];
            nknown += 1;
        }
    }
    return ensure_packages(known, nknown, file, why, why_size);
}
