/* The kind of a document: Unicode or 8-bit (dockind.h; docs/nutex.md, "Unicode documents and OpenType fonts").
 *
 * The packages and classes that need a Unicode engine are the table unicode_packages below: the one place where the C sources name
 * packages (AGENTS.md), since it chooses the format and not how a package works.
 *
 * The preamble is scanned as text, not run: comments are skipped, and the scan stops at \begin{document}. It looks at \documentclass,
 * \LoadClass, \usepackage and \RequirePackage (an optional argument, then a comma list of names), and follows \input{NAME} and
 * \input NAME into files of the working directory (NAME.tex, else NAME; the client's buffers first), at most INPUT_DEPTH_MAX deep and
 * INPUT_FILES_MAX files in all. Of each file at most PREAMBLE_MAX_BYTES are read; the first read is PREAMBLE_FIRST_BYTES and grows
 * only while the scan runs off its end, so a long document costs no more than its preamble. */
#define _POSIX_C_SOURCE 200809L
#include "dockind.h"
#include "buffers.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    LIST_NAME_MAX = 64,                     /* bytes of a package name looked at; a longer one is no listed one */
    PATH_BYTES_MAX = 4096,
    INPUT_DEPTH_MAX = 8,
    INPUT_FILES_MAX = 32,
    LOCAL_STYLES_MAX = 256,                 /* .sty and .cls files of the working directory in a fingerprint */
    MAGIC_LINE_MAX = 256,                   /* bytes of a magic comment line that are looked at */
};
#define PREAMBLE_FIRST_BYTES ((size_t)64 << 10)
#define PREAMBLE_MAX_BYTES ((size_t)4 << 20)

/* Packages and classes that need a Unicode engine, as they are written in \\usepackage or \\documentclass. */
static const char *const unicode_packages[] = {
    /* fonts */
    "fontspec", "unicode-math", "mathspec", "fontsetup", "realscripts", "xltxtra", "xunicode", "xunicode-addon", "fontwrap",
    /* languages and scripts */
    "polyglossia", "xeCJK", "xeCJKfntef", "xepersian", "bidi", "arabxetex", "xgreek", "xetexko", "xecyr", "ucharclasses",
    "zhspacing",
};

static bool listed(const char *name) {
    for (size_t i = 0; i < sizeof unicode_packages / sizeof unicode_packages[0]; ++i) {
        if (strcmp(unicode_packages[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    return S_ISREG(st.st_mode);
}

/* ---- reading a file ---- */

/* At most `want` bytes of the start of `path`, in a fresh allocation: the client's buffer if the file is buffered, else the disk's.
 * *whole: these are all its bytes. False when it cannot be read (no message: the build reports a missing main file, and a missing
 * \input file of the preamble is left to the build too). */
static bool read_prefix(const char *path, size_t want, uint8_t **data, size_t *length, bool *whole) {
    BufferView view;
    if (buffer_find(path, &view)) {
        size_t n = view.length;
        *whole = true;
        if (n > want) {
            n = want;
            *whole = false;
        }
        uint8_t *copy = malloc(n + 1);
        if (copy == NULL) {
            return false;
        }
        memcpy(copy, view.data, n);
        *data = copy;
        *length = n;
        return true;
    }
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    struct stat st;
    if (fstat(fileno(file), &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(file);
        return false;
    }
    size_t size = (size_t)st.st_size;
    size_t n = size;
    *whole = true;
    if (n > want) {
        n = want;
        *whole = false;
    }
    uint8_t *bytes = malloc(n + 1);
    if (bytes == NULL) {
        fclose(file);
        return false;
    }
    size_t got = fread(bytes, 1, n, file);
    bool failed = ferror(file) != 0;
    if (fclose(file) != 0) {
        failed = true;
    }
    if (failed) {
        free(bytes);
        return false;
    }
    if (got < n) {
        *whole = true;                      /* (the file shrank since its size was read: what was read is all of it now) */
    }
    *data = bytes;
    *length = got;
    return true;
}

/* ---- the magic comment ---- */

enum { MAGIC_NONE, MAGIC_UNICODE, MAGIC_8BIT };

/* What one line says: its bytes without spaces and tabs, in lower case, must begin "%!texprogram=" or "%!texts-program=". */
static int magic_of_line(const uint8_t *line, size_t length) {
    char lower[MAGIC_LINE_MAX + 1];
    size_t n = 0;
    for (size_t i = 0; i < length && n < MAGIC_LINE_MAX; ++i) {
        char c = (char)line[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        lower[n] = c;
        n += 1;
    }
    lower[n] = 0;
    static const char *const forms[] = {"%!texprogram=", "%!texts-program="};
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; ++i) {
        size_t k = strlen(forms[i]);
        if (strncmp(lower, forms[i], k) != 0) {
            continue;
        }
        const char *engine = lower + k;
        if (strcmp(engine, "xelatex") == 0 || strcmp(engine, "xetex") == 0) {
            return MAGIC_UNICODE;
        }
        if (strcmp(engine, "pdflatex") == 0 || strcmp(engine, "pdftex") == 0) {
            return MAGIC_8BIT;
        }
    }
    return MAGIC_NONE;
}

/* The first magic comment among the lines that begin the file and are comments or blank. A line ends at LF, CR or CR LF, as TeX
 * reads its lines (a file with CR alone between lines is read as lines by TeX too). */
static int magic_of(const uint8_t *text, size_t length) {
    size_t i = 0;
    while (i < length) {
        size_t end = i;
        while (end < length && text[end] != '\n' && text[end] != '\r') {
            end += 1;
        }
        size_t first = i;
        while (first < end && (text[first] == ' ' || text[first] == '\t' || text[first] == '\r')) {
            first += 1;
        }
        if (first < end) {
            if (text[first] != '%') {
                return MAGIC_NONE;
            }
            int magic = magic_of_line(text + first, end - first);
            if (magic != MAGIC_NONE) {
                return magic;
            }
        }
        i = end + 1;
        if (end < length && text[end] == '\r' && i < length && text[i] == '\n') {
            i += 1;
        }
    }
    return MAGIC_NONE;
}

/* ---- arXiv's 00README ---- */

static bool is_letter_or_digit(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* What the compiler named in a 00README says: the first "compiler" key of the text (00README.json's "compiler" : "xelatex", or
 * 00README.yaml's compiler: xelatex), its value compared as the magic comment's engine is. */
static int readme_compiler(const uint8_t *text, size_t length) {
    static const char key[] = "compiler";
    size_t k = sizeof key - 1;
    for (size_t i = 0; i + k <= length; ++i) {
        if (memcmp(text + i, key, k) != 0) {
            continue;
        }
        size_t j = i + k;
        if (j < length && text[j] == '"') {
            j += 1;
        }
        while (j < length && (text[j] == ' ' || text[j] == '\t')) {
            j += 1;
        }
        if (j >= length || text[j] != ':') {
            continue;
        }
        j += 1;
        while (j < length && (text[j] == ' ' || text[j] == '\t' || text[j] == '"')) {
            j += 1;
        }
        char engine[16];
        size_t n = 0;
        while (j < length && n + 1 < sizeof engine && is_letter_or_digit(text[j])) {
            char c = (char)text[j];
            if (c >= 'A' && c <= 'Z') {
                c = (char)(c - 'A' + 'a');
            }
            engine[n] = c;
            n += 1;
            j += 1;
        }
        engine[n] = 0;
        if (strcmp(engine, "xelatex") == 0 || strcmp(engine, "xetex") == 0) {
            return MAGIC_UNICODE;
        }
        if (strcmp(engine, "pdflatex") == 0 || strcmp(engine, "pdftex") == 0 || strcmp(engine, "latex") == 0) {
            return MAGIC_8BIT;
        }
        return MAGIC_NONE;
    }
    return MAGIC_NONE;
}

/* The compiler that arXiv's 00README.json, 00README.yaml or 00README in the main file's directory names (README_NAMES, the first
 * that exists), as a magic comment would say it. */
static int readme_magic(const char *input) {
    static const char *const names[] = {"00README.json", "00README.yaml", "00README"};
    const char *slash = strrchr(input, '/');
    size_t dir_length = 0;
    if (slash != NULL) {
        dir_length = (size_t)(slash - input) + 1;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        char path[PATH_BYTES_MAX];
        if (dir_length + strlen(names[i]) + 1 > sizeof path) {
            return MAGIC_NONE;
        }
        memcpy(path, input, dir_length);
        memcpy(path + dir_length, names[i], strlen(names[i]) + 1);
        uint8_t *text;
        size_t length;
        bool whole;
        if (!read_prefix(path, PREAMBLE_FIRST_BYTES, &text, &length, &whole)) {
            continue;
        }
        int magic = readme_compiler(text, length);
        free(text);
        return magic;
    }
    return MAGIC_NONE;
}

/* ---- the preamble ---- */

typedef enum {
    SCAN_GO_ON,                 /* the text ended inside the preamble */
    SCAN_SHORT,                 /* the scan ran off the end of a partial read: read more and scan again */
    SCAN_DONE,                  /* \begin{document}, or the answer is known */
} ScanStatus;

typedef struct {
    bool saw_class;             /* a \documentclass (or \LoadClass) was seen */
    bool saw_listed;            /* a listed package or class was loaded */
    int files;                  /* files read so far */
    uint64_t hash;              /* FNV-1a of the bytes scanned, each file to where its scan stopped (doc_kind_fingerprint) */
} Scan;

static uint64_t fnv_more(uint64_t hash, const uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

typedef struct {
    const uint8_t *text;
    size_t length;
    size_t i;
} Cursor;

static bool is_letter(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Passes over spaces, line ends and comments. False when the text ends. */
static bool skip_blank(Cursor *c) {
    while (c->i < c->length) {
        uint8_t b = c->text[c->i];
        if (is_space(b)) {
            c->i += 1;
            continue;
        }
        if (b == '%') {
            while (c->i < c->length && c->text[c->i] != '\n' && c->text[c->i] != '\r') {
                c->i += 1;
            }
            continue;
        }
        return true;
    }
    return false;
}

/* Passes over an optional argument that opens with [ at c->i, to the ] outside braces that closes it, comments skipped. False when
 * the text ends first. */
static bool skip_optional(Cursor *c) {
    int braces = 0;
    c->i += 1;
    while (c->i < c->length) {
        uint8_t b = c->text[c->i];
        c->i += 1;
        if (b == '\\') {
            c->i += 1;                      /* (an escaped character never opens or closes) */
            continue;
        }
        if (b == '%') {
            while (c->i < c->length && c->text[c->i] != '\n' && c->text[c->i] != '\r') {
                c->i += 1;
            }
            continue;
        }
        if (b == '{') {
            braces += 1;
            continue;
        }
        if (b == '}') {
            braces -= 1;
            continue;
        }
        if (b == ']' && braces <= 0) {
            return true;
        }
    }
    return false;
}

static void note_name(Scan *scan, const char *name, bool is_class) {
    if (is_class) {
        scan->saw_class = true;
    }
    if (listed(name)) {
        scan->saw_listed = true;
    }
}

/* The arguments of \documentclass, \LoadClass, \usepackage or \RequirePackage at c->i: an optional [...], then {a, b, ...}. Each name
 * is noted. SCAN_SHORT when the text ended inside them. */
static ScanStatus scan_load(Cursor *c, Scan *scan, bool is_class, bool whole) {
    if (!skip_blank(c)) {
        if (whole) {
            return SCAN_GO_ON;
        }
        return SCAN_SHORT;
    }
    if (c->text[c->i] == '[') {
        if (!skip_optional(c)) {
            if (whole) {
                return SCAN_GO_ON;
            }
            return SCAN_SHORT;
        }
        if (!skip_blank(c)) {
            if (whole) {
                return SCAN_GO_ON;
            }
            return SCAN_SHORT;
        }
    }
    if (c->text[c->i] != '{') {
        return SCAN_GO_ON;                  /* (not a load we can read: \usepackage\x and the like) */
    }
    c->i += 1;
    char name[LIST_NAME_MAX + 1];
    size_t n = 0;
    bool too_long = false;
    while (c->i < c->length) {
        uint8_t b = c->text[c->i];
        c->i += 1;
        if (b == '%') {
            while (c->i < c->length && c->text[c->i] != '\n' && c->text[c->i] != '\r') {
                c->i += 1;
            }
            continue;
        }
        if (is_space(b)) {
            continue;
        }
        if (b == ',' || b == '}') {
            name[n] = 0;
            if (n > 0 && !too_long) {
                note_name(scan, name, is_class);
            }
            n = 0;
            too_long = false;
            if (b == '}') {
                return SCAN_GO_ON;
            }
            continue;
        }
        if (n >= LIST_NAME_MAX) {
            too_long = true;
            continue;
        }
        name[n] = (char)b;
        n += 1;
    }
    if (whole) {
        return SCAN_GO_ON;
    }
    return SCAN_SHORT;
}

static ScanStatus scan_file(const char *path, Scan *scan, int depth);

/* The name after \input at c->i: {NAME}, or NAME up to a space, a line end, a backslash, a brace or a comment. The file is scanned
 * in its turn. */
static ScanStatus scan_input(Cursor *c, Scan *scan, int depth, bool whole) {
    while (c->i < c->length && (c->text[c->i] == ' ' || c->text[c->i] == '\t')) {
        c->i += 1;
    }
    if (c->i >= c->length) {
        if (whole) {
            return SCAN_GO_ON;
        }
        return SCAN_SHORT;
    }
    bool braced = c->text[c->i] == '{';
    if (braced) {
        c->i += 1;
    }
    char name[PATH_BYTES_MAX];
    size_t n = 0;
    bool ended = false;
    while (c->i < c->length) {
        uint8_t b = c->text[c->i];
        if (braced && b == '}') {
            c->i += 1;
            ended = true;
            break;
        }
        if (!braced && (is_space(b) || b == '\\' || b == '{' || b == '}' || b == '%')) {
            ended = true;
            break;
        }
        if (braced && (b == '\n' || b == '\r' || b == '%')) {
            return SCAN_GO_ON;              /* (a name with a line end or a comment in it: not one we look for) */
        }
        if (n + sizeof ".tex" >= sizeof name) {
            return SCAN_GO_ON;              /* (longer than any path: the build reports it) */
        }
        name[n] = (char)b;
        n += 1;
        c->i += 1;
    }
    if (!ended && !whole) {
        return SCAN_SHORT;
    }
    if (n == 0) {
        return SCAN_GO_ON;
    }
    if (depth + 1 > INPUT_DEPTH_MAX || scan->files >= INPUT_FILES_MAX) {
        return SCAN_GO_ON;
    }
    memcpy(name + n, ".tex", sizeof ".tex");
    BufferView view;
    bool buffered = buffer_find(name, &view);
    if (buffered || is_file(name)) {
        return scan_file(name, scan, depth + 1);
    }
    name[n] = 0;                            /* (TeX's order: NAME.tex, then NAME) */
    return scan_file(name, scan, depth + 1);
}

/* Scans text[0, length) of one file. `whole`: the text is all of the file. *stop: where the scan stopped. */
static ScanStatus scan_text_at(const uint8_t *text, size_t length, bool whole, Scan *scan, int depth, size_t *stop);

/* The same, adding the bytes scanned to the scan's hash. */
static ScanStatus scan_text(const uint8_t *text, size_t length, bool whole, Scan *scan, int depth) {
    size_t stop = 0;
    ScanStatus status = scan_text_at(text, length, whole, scan, depth, &stop);
    if (status != SCAN_SHORT) {
        scan->hash = fnv_more(scan->hash, text, stop);
    }
    return status;
}

static ScanStatus scan_text_at(const uint8_t *text, size_t length, bool whole, Scan *scan, int depth, size_t *stop) {
    Cursor c = {text, length, 0};
    *stop = length;
    while (c.i < c.length) {
        uint8_t b = c.text[c.i];
        if (b == '%') {
            while (c.i < c.length && c.text[c.i] != '\n' && c.text[c.i] != '\r') {
                c.i += 1;
            }
            continue;
        }
        if (b != '\\') {
            c.i += 1;
            continue;
        }
        c.i += 1;
        size_t start = c.i;
        while (c.i < c.length && is_letter(c.text[c.i])) {
            c.i += 1;
        }
        if (c.i == start) {
            c.i += 1;                       /* (a control symbol: \%, \\ and the like) */
            continue;
        }
        if (c.i == c.length && !whole) {
            return SCAN_SHORT;              /* (the name may go on) */
        }
        size_t n = c.i - start;
        const char *word = (const char *)(c.text + start);
        ScanStatus status = SCAN_GO_ON;
        if ((n == 13 && memcmp(word, "documentclass", 13) == 0) || (n == 9 && memcmp(word, "LoadClass", 9) == 0)) {
            status = scan_load(&c, scan, true, whole);
        } else if ((n == 10 && memcmp(word, "usepackage", 10) == 0) || (n == 14 && memcmp(word, "RequirePackage", 14) == 0)) {
            status = scan_load(&c, scan, false, whole);
        } else if (n == 5 && memcmp(word, "input", 5) == 0) {
            status = scan_input(&c, scan, depth, whole);
        } else if (n == 5 && memcmp(word, "begin", 5) == 0) {
            if (!skip_blank(&c)) {
                status = SCAN_GO_ON;
                if (!whole) {
                    status = SCAN_SHORT;
                }
            } else if (c.length - c.i < sizeof "{document}" - 1) {
                status = SCAN_GO_ON;
                if (!whole) {
                    status = SCAN_SHORT;
                }
            } else if (memcmp(c.text + c.i, "{document}", sizeof "{document}" - 1) == 0) {
                status = SCAN_DONE;
                *stop = c.i;
            }
        }
        if (status != SCAN_GO_ON) {
            return status;
        }
        if (scan->saw_class && scan->saw_listed) {
            *stop = c.i;
            return SCAN_DONE;
        }
    }
    if (whole) {
        return SCAN_GO_ON;
    }
    return SCAN_SHORT;
}

/* Scans one file, reading more of it while the scan runs off the end of what was read. */
static ScanStatus scan_file(const char *path, Scan *scan, int depth) {
    scan->files += 1;
    size_t want = PREAMBLE_FIRST_BYTES;
    for (;;) {
        uint8_t *text;
        size_t length;
        bool whole;
        if (!read_prefix(path, want, &text, &length, &whole)) {
            return SCAN_GO_ON;
        }
        ScanStatus status = scan_text(text, length, whole, scan, depth);
        free(text);
        if (status != SCAN_SHORT) {
            return status;
        }
        if (want >= PREAMBLE_MAX_BYTES) {
            return SCAN_GO_ON;              /* (a preamble beyond the bound is not looked at further) */
        }
        want *= 4;
    }
}

bool doc_kind_unicode(const char *input, bool latex, bool *forced) {
    *forced = false;
    uint8_t *text;
    size_t length;
    bool whole;
    if (!read_prefix(input, PREAMBLE_FIRST_BYTES, &text, &length, &whole)) {
        return false;
    }
    int magic = magic_of(text, length);
    free(text);
    if (magic == MAGIC_UNICODE) {
        *forced = true;
        return true;
    }
    if (magic == MAGIC_8BIT) {
        *forced = true;
        return false;
    }
    magic = readme_magic(input);
    if (magic == MAGIC_UNICODE) {
        *forced = true;
        return true;
    }
    if (magic == MAGIC_8BIT) {
        *forced = true;
        return false;
    }
    if (!latex) {
        return false;
    }
    Scan scan = {false, false, 0, 0};
    scan_file(input, &scan, 0);
    return scan.saw_class && scan.saw_listed;
}

/* Whether `name` ends in `suffix`. */
static bool ends_with(const char *name, size_t n, const char *suffix) {
    size_t k = strlen(suffix);
    if (n < k) {
        return false;
    }
    return memcmp(name + n - k, suffix, k) == 0;
}

bool doc_kind_listed_file(const char *path) {
    const char *base = strrchr(path, '/');
    if (base == NULL) {
        base = path;
    } else {
        base += 1;
    }
    size_t n = strlen(base);
    if (!ends_with(base, n, ".sty") && !ends_with(base, n, ".cls")) {
        return false;
    }
    size_t stem = n - 4;
    if (stem == 0 || stem > LIST_NAME_MAX) {
        return false;
    }
    char name[LIST_NAME_MAX + 1];
    memcpy(name, base, stem);
    name[stem] = 0;
    return listed(name);
}

/* Compares two names for qsort. */
static int compare_names(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

uint64_t doc_kind_fingerprint(const char *input) {
    Scan scan = {false, false, 0, 14695981039346656037ULL};
    scan_file(input, &scan, 0);
    uint64_t hash = scan.hash;
    /* the classes and packages of the working directory, in the order of their names */
    DIR *dir = opendir(".");
    if (dir == NULL) {
        fprintf(stderr, "NuTeX: cannot list the working directory: %s\n", strerror(errno));
        return hash;
    }
    char *names[LOCAL_STYLES_MAX];
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < LOCAL_STYLES_MAX) {
        size_t n = strlen(entry->d_name);
        if (!ends_with(entry->d_name, n, ".sty") && !ends_with(entry->d_name, n, ".cls")) {
            continue;
        }
        names[count] = strdup(entry->d_name);
        if (names[count] == NULL) {
            break;                          /* (out of memory: the files so far count) */
        }
        count += 1;
    }
    if (closedir(dir) != 0) {
        fprintf(stderr, "NuTeX: closing the working directory: %s\n", strerror(errno));
    }
    qsort(names, count, sizeof names[0], compare_names);
    for (size_t i = 0; i < count; ++i) {
        hash = fnv_more(hash, (const uint8_t *)names[i], strlen(names[i]) + 1);
        uint8_t *text;
        size_t length;
        bool whole;
        if (read_prefix(names[i], PREAMBLE_MAX_BYTES, &text, &length, &whole)) {
            hash = fnv_more(hash, text, length);
            free(text);
        }
        free(names[i]);
    }
    return hash;
}
