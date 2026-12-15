/* Files: \input, \openin, \read, \openout, \write, \scantokens. Output files are virtual. */
#define _POSIX_C_SOURCE 200809L
#include "dockind.h"
#include "stage.h"
#include "tex.h"

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

bool file_read_all(const char *path, uint8_t **data, size_t *length) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    /* room for the whole of a regular file at once (a format is megabytes), and one byte more so that its end is seen */
    size_t capacity = 4096, used = 0;
    struct stat st;
    if (fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        capacity = (size_t)st.st_size + 1;
    }
    uint8_t *buffer = xmalloc(capacity);
    for (size_t got; (got = fread(buffer + used, 1, capacity - used, file)) > 0;) {
        used += got;
        if (used == capacity) { capacity *= 2; buffer = xrealloc(buffer, capacity); }
    }
    bool ok = !ferror(file);
    fclose(file);
    if (!ok) { free(buffer); return false; }
    *data = buffer;
    *length = used;
    return true;
}

int read_state(TexState *s, long i) { return (int)cell_get(s, CELL(REGION_STREAM, 2 * i)); }
static void set_read_state(TexState *s, long i, int v) { cell_set(s, CELL(REGION_STREAM, 2 * i), v, true); }
static size_t read_position(TexState *s, long i) { return (size_t)cell_get(s, CELL(REGION_STREAM, 2 * i + 1)); }
static void set_read_position(TexState *s, long i, size_t v) { cell_set(s, CELL(REGION_STREAM, 2 * i + 1), (Value)v, true); }
static bool write_open(TexState *s, long j) { return cell_get(s, CELL(REGION_STREAM, 32 + 2 * j)) != 0; }
static void set_write_open(TexState *s, long j, bool v) { cell_set(s, CELL(REGION_STREAM, 32 + 2 * j), v, true); }
static long write_vfile(TexState *s, long j) { return (long)cell_get(s, CELL(REGION_STREAM, 33 + 2 * j)); }
static void set_write_vfile(TexState *s, long j, long v) { cell_set(s, CELL(REGION_STREAM, 33 + 2 * j), v, true); }
static uint32_t read_content(TexState *s, long i) { return (uint32_t)cell_get(s, CELL(REGION_STREAM, 64 + i)); }
static void set_read_content(TexState *s, long i, uint32_t v) { cell_set(s, CELL(REGION_STREAM, 64 + i), v, true); }

/* Virtual files (roadmap 5.7): the table of them is the cell PS_VFILE_DIR (its value is the
 * identity of the list of names), the content of each is the cell VFILE_CELL(i) holding a chain node (ident.c). Looking
 * a name up reads the directory and reading a file reads its content cell. Appending to a file writes its content cell
 * without reading it: what an append does does not depend on what the file held, so the recorder replays the write as
 * relative, the chain extended by the same bytes from whatever value it finds (rec_fold in record.c, roadmap 5.24).
 * The bytes themselves are derived data that follow the cells: the effects a unit records (VOps in record.c) say how
 * to extend or shrink them. */
#define VFILE_CELL(i) CELL(REGION_VFILE, (uint32_t)(i))

/* The content of virtual file `v`, read. An append earlier in this piece wrote the cell without reading it, so cell_get notes
 * nothing; what is read here also depends on what the file held before the piece, which is then noted as a read too. */
static uint32_t vfile_content(TexState *s, long v) {
    uint32_t content = (uint32_t)cell_get(s, VFILE_CELL(v));
    rec_read_written(s, VFILE_CELL(v));
    return content;
}

/* "./x" and "x" are the same file, as they are for the operating system the files would live in */
static const char *skip_dot_slash(const char *name) {
    while (name[0] == '.' && name[1] == '/') { name += 2; while (*name == '/') ++name; }
    return name;
}

/* The last virtual file at `name`, of any kind (VFileKind: a file TeX or a shell command wrote, or the mark of what a command removed or
 * made), or -1. */
static long vfile_find(TexState *s, const char *name) {
    (void)cell_get(s, CELL(REGION_PSEUDO, PS_VFILE_DIR));
    name = skip_dot_slash(name);
    for (size_t i = s->vfile_count; i-- > 0;) {
        if (strcmp(skip_dot_slash(vfile_path(s->vfiles[i].name)), name) == 0) {
            return (long)i;
        }
    }
    return -1;
}

long vfile_lookup(TexState *s, const char *path) {
    return vfile_find(s, path);
}

uint32_t vfile_read(TexState *s, long index) {
    return vfile_content(s, index);
}

/* A FILE content cell read by a lookup: its value, or (`size_only`) whether the file exists and its length alone (5.60). */
static uint32_t content_cell_get(TexState *s, Cell cell, bool size_only) {
    if (!size_only) {
        return (uint32_t)cell_get(s, cell);
    }
    rec_note_file_size_read(s, cell);
    return (uint32_t)cell_peek(s, cell);
}

/* The content id of the disk file a relative or absolute name finds, or 0, through FILE cells (their reads are the lookup's reads).
 * web2c's open_input: with an output directory, a relative name is looked for there first, so that a run finds the .aux and the other
 * files it wrote there the run before. read_file_source and file_identity both look up through this, so their reads are the same.
 * *disk_path: the path whose FILE cell gave the content (s->fpaths; the output directory's copy or the name itself), or NULL.
 * `size_only`: the caller depends on whether each file exists and on the length of the one found, not on its bytes (5.60): the reads
 * are READ_FSIZE keys. */
static uint32_t disk_content(TexState *s, const char *path, const char **disk_path, bool size_only) {
    *disk_path = NULL;
    if (s->output_dir != NULL && path[0] != '/') {
        size_t size = strlen(s->output_dir) + 1 + strlen(path) + 1;
        char *joined = xmalloc(size);
        snprintf(joined, size, "%s/%s", s->output_dir, path);
        long joined_id = fpath_id(s, joined);
        free(joined);
        uint32_t found = content_cell_get(s, CELL(REGION_FILE, 2 * joined_id), size_only);
        if (found != 0) {
            *disk_path = s->fpaths[joined_id];
            return found;
        }
    }
    long id = fpath_id(s, path);
    uint32_t content = content_cell_get(s, CELL(REGION_FILE, 2 * id), size_only);
    if (content != 0) {
        *disk_path = s->fpaths[id];
    }
    return content;
}

/* The bytes of the disk file at `disk_path` (a path of s->fpaths, as disk_content gave it: the name of a file level read from disk),
 * without noting a read: a replayed opener (record.c, 5.57) opens again the file it opened, whose lookup and content its reads have
 * already compared. False when there is none. The data is a fresh copy. */
bool file_disk_bytes(TexState *s, const char *disk_path, uint8_t **data, size_t *length) {
    long id = fpath_id(s, disk_path);
    uint32_t content = (uint32_t)cell_peek(s, CELL(REGION_FILE, 2 * id));
    if (content == 0) {
        return false;
    }
    const Blob *blob = blob_get(s, content);
    *data = xmalloc(blob->length + 1);
    if (blob->length > 0) {
        memcpy(*data, blob->data, blob->length);
    }
    *length = blob->length;
    return true;
}

/* Reads a file written by this run, or one on disk (a FILE cell); *disk_path is NULL for the first and the path whose FILE cell gave the
 * content for the second (disk_content). The data is a fresh copy. */
static bool read_file_source(TexState *s, const char *path, uint8_t **data, size_t *length, const char **disk_path, bool size_only) {
    *disk_path = NULL;
    long v = vfile_find(s, path);
    /* a format build reads no file of the working directory, only what it wrote itself; an absolute path (/dev/null) is explicit */
    if (v < 0 && s->tree_only && path[0] != '/') return false;
    if (v >= 0 && !vfile_is_file(s->vfiles[v].name)) {
        /* a shell command removed it, or made a directory there (shell.c): what the disk holds is not the build's */
        manifest_note(s, path, NULL, 0, true);
        return false;
    }
    if (v >= 0) {
        (void)vfile_content(s, v);
        StrBuf *b = &s->vfiles[v].data;
        *data = xmalloc(b->length + 1);
        if (b->length) memcpy(*data, b->data, b->length);
        *length = b->length;
        return true;
    }
    const char *found_path = NULL;
    uint32_t content = disk_content(s, path, &found_path, size_only);
    if (!content) { manifest_note(s, path, NULL, 0, true); return false; }
    const Blob *blob = blob_get(s, content);
    *data = xmalloc(blob->length + 1);
    if (blob->length) memcpy(*data, blob->data, blob->length);
    *length = blob->length;
    manifest_note(s, path, *data, *length, false);
    *disk_path = found_path;
    return true;
}

bool read_file_any(TexState *s, const char *path, uint8_t **data, size_t *length) {
    const char *disk_path = NULL;
    return read_file_source(s, path, data, length, &disk_path, false);
}

/* What read_file_any would find for `path`, with the same reads (the directory of the virtual files and the content cell of the
 * file), without the data: a file this run wrote (its content chain), a file on disk (its content id), or neither (the caller may
 * go on to the TeX tree). Derived caches that spare a lookup call this, so that a unit's read set does not depend on whether a
 * cache was warm; equal identities mean equal bytes, so a cache keyed on it is right in every timeline. */
void file_identity(TexState *s, const char *path, FileIdentity *out) {
    out->kind = FILE_ID_NONE;
    out->id = 0;
    long v = vfile_find(s, path);
    if (v >= 0 && !vfile_is_file(s->vfiles[v].name)) {
        return;
    }
    if (v >= 0) {
        out->kind = FILE_ID_VIRTUAL;
        out->id = vfile_content(s, v);
        return;
    }
    if (s->tree_only && path[0] != '/') {
        return;
    }
    const char *disk_path = NULL;
    uint32_t content = disk_content(s, path, &disk_path, false);
    if (content == 0) {
        return;
    }
    out->kind = FILE_ID_DISK;
    out->id = content;
}

/* Modification time of a disk file, or -1: the second FILE cell of its path. */
long file_mtime(TexState *s, const char *path) {
    long id = fpath_id(s, path);
    return (long)cell_get(s, CELL(REGION_FILE, 2 * id + 1)) - 1;
}

/* Virtual file creation and growth, with the effects that record.c replays. `path` is the name as stored (VFileKind). */
static long vfile_create(TexState *s, const char *path) {
    /* The directory cell holds the identity of the whole list of names (a chain, as the content of a file is), not
     * their number: a unit that looks a name up depends on which name has which index (edit fuzzer, seed 111). */
    uint32_t parent = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_VFILE_DIR));
    long index = (long)s->vfile_count;
    s->vfiles = xrealloc(s->vfiles, (s->vfile_count + 1) * sizeof *s->vfiles);
    VFile *v = &s->vfiles[s->vfile_count];
    memset(v, 0, sizeof *v);
    v->name = xstrdup(path);
    ++s->vfile_count;
    cell_set(s, CELL(REGION_PSEUDO, PS_VFILE_DIR), vchain_intern(s, parent, (const uint8_t *)path, strlen(path) + 1), true);
    rec_vop_new(s, v->name);
    return index;
}

/* The bytes of file `index` from `before` on were just appended: extend its chain. */
static void vfile_appended(TexState *s, long index, size_t before) {
    StrBuf *d = &s->vfiles[index].data;
    size_t n = d->length - before;
    if (n == 0) return;
    uint32_t parent = (uint32_t)cell_peek(s, VFILE_CELL(index));    /* (not a read: the write is relative, see above) */
    cell_set(s, VFILE_CELL(index), vchain_intern(s, parent, d->data + before, n), true);
    rec_vop_append(s, index, d->data + before, n);
}

long vfile_add(TexState *s, const char *name, const uint8_t *data, size_t length) {
    long index = vfile_create(s, name);
    if (length > 0) {
        strbuf_append_bytes(&s->vfiles[index].data, data, length);
        vfile_appended(s, index, 0);
    }
    return index;
}

/* The manifest of a format build: the files that were read, with a hash of their content, and the names looked for in vain. */
void manifest_note(TexState *s, const char *name, const uint8_t *data, size_t length, bool missing) {
    if (!s->man_on) return;
    for (size_t i = 0; i < s->nman; ++i) if (s->man[i].missing == missing && !strcmp(s->man[i].name, name)) return;
    s->man = xgrow(s->man, &s->man_cap, s->nman + 1, sizeof *s->man, 64);
    struct ManEnt *e = &s->man[s->nman++];
    e->name = xstrdup(name);
    e->missing = missing;
    e->hash = missing ? 0 : fnv1a64(FNV1A64_START, data, length);
    e->size = 0; e->mtime = 0;
    struct stat st;
    if (!missing && stat(name, &st) == 0) { e->size = (uint64_t)st.st_size; e->mtime = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec; }
}

/* kpathsea's last resort (texmf_casefold_search, on in TeX Live): a relative name found nowhere as written is looked for in its
 * directory with the letters of either case. Returns the path of the entry that matches (the first in strcmp order, where kpathsea
 * takes the first the directory lists), or NULL. (The listing itself is not a tracked read: the file found is read through its own
 * FILE cell, and a later file of the exact name is seen by the exact lookups before this one; a second spelling added later is not.) */
static char *casefold_match(const char *name) {
    const char *slash = strrchr(name, '/');
    const char *base = name;
    char *dir = NULL;
    if (slash != NULL) {
        size_t dir_length = (size_t)(slash - name);
        dir = xmalloc(dir_length + 1);
        memcpy(dir, name, dir_length);
        dir[dir_length] = 0;
        base = slash + 1;
    } else {
        dir = xstrdup(".");
    }
    if (base[0] == 0) {
        free(dir);
        return NULL;
    }
    DIR *listing = opendir(dir);
    if (listing == NULL) {
        /* (no such directory: nothing matches, as for kpathsea) */
        free(dir);
        return NULL;
    }
    char *match = NULL;
    for (struct dirent *entry = readdir(listing); entry != NULL; entry = readdir(listing)) {
        if (strcasecmp(entry->d_name, base) != 0 || strcmp(entry->d_name, base) == 0) {
            continue;
        }
        if (match == NULL || strcmp(entry->d_name, match) < 0) {
            free(match);
            match = xstrdup(entry->d_name);
        }
    }
    if (closedir(listing) != 0) {
        /* (the listing was read to the end: a failure to close it changes nothing found) */
    }
    if (match == NULL) {
        free(dir);
        return NULL;
    }
    char *path = NULL;
    if (slash != NULL) {
        size_t size = strlen(dir) + 1 + strlen(match) + 1;
        path = xmalloc(size);
        snprintf(path, size, "%s/%s", dir, match);
    } else {
        path = xstrdup(match);
    }
    free(dir);
    free(match);
    return path;
}

/* TeX's file lookup for \input and \openin: name.tex first, then the name as given. *disk_path: when the file found was read from disk
 * through its FILE cell (not a file this run wrote, not one of the TeX tree), the path of that cell (in the output directory or not),
 * else NULL. With `pipe` (\input and \openin) and --shell-escape, a name beginning with | is a command whose standard output is the
 * file, as in web2c's open_in_or_pipe (shell_pipe); the name found is the name as given. Elsewhere (\pdffilesize and the other
 * primitives that look for a file, kpathsea's lookups) such a name is a file name like any other. */
static bool open_input_file(TexState *s, const StrBuf *name, char **found, uint8_t **data, size_t *length, const char **disk_path,
                            bool size_only, bool pipe) {
    *disk_path = NULL;
    size_t n = name->length;
    char *plain = xmalloc(n + 5);
    memcpy(plain, name->data, n);
    plain[n] = 0;
    bool has_tex = n >= 4 && !memcmp(name->data + n - 4, ".tex", 4);
    bool ok = false;
    *found = NULL;
    if (n == 0) { free(plain); return false; }
    if (s->shell_escape && plain[0] == '|' && pipe) {
        /* (the command is the name after the bar; the name is made again after it ran, so that nothing is held if the job ends there) */
        char *command = xmalloc(n);
        memcpy(command, plain + 1, n - 1);
        command[n - 1] = 0;
        free(plain);
        bool stopped = shell_pipe(s, command, data, length);
        if (stopped) {
            rec_shell_interrupted(s);
        }
        *found = xmalloc(n + 1);
        memcpy(*found, name->data, n);
        (*found)[n] = 0;
        return true;
    }
    if (!has_tex) {
        char *with_tex = xmalloc(n + 5);
        memcpy(with_tex, plain, n);
        memcpy(with_tex + n, ".tex", 5);
        if (read_file_source(s, with_tex, data, length, disk_path, size_only)) { *found = with_tex; ok = true; }
        else free(with_tex);
    }
    if (!ok && read_file_source(s, plain, data, length, disk_path, size_only)) { *found = plain; return true; }
    if (!ok && plain[0] != '/') {            /* the TeX tree */
        char *path = NULL;
        char why[1024];
        TreeResult result = TREE_ABSENT;
        if (!has_tex) {                      /* kpathsea tries name.tex first for any name that does not end in .tex */
            char *with_tex = xmalloc(n + 5);
            memcpy(with_tex, plain, n);
            memcpy(with_tex + n, ".tex", 5);
            result = tree_get(&s->tree, "tex", with_tex, &path, why, sizeof why);
            free(with_tex);
        }
        if (result == TREE_ABSENT) {
            result = tree_get(&s->tree, "tex", plain, &path, why, sizeof why);
        }
        if (result == TREE_FAILED) {
            free(plain);                     /* (before the jump that ends the job) */
            tex_fetch_failed(s, why);
        }
        if (path && file_read_all(path, data, length)) { *found = path; ok = true; manifest_note(s, path, *data, *length, false); }
        else free(path);
        if (!ok) manifest_note(s, plain, NULL, 0, true);
    }
    if (!ok && plain[0] != '/' && !s->tree_only) {
        /* (the file found is the name printed: "(./lower.tex" for \input{Lower}, "<./orcid-ID.png>" at the shipout of the image
         * \pdfximage{Orcid-ID.png} read, as kpathsea returns the entry of the directory) */
        for (int pass = 0; pass < 2 && !ok; ++pass) {
            char *wanted = NULL;
            if (pass == 0 && !has_tex) {
                wanted = xmalloc(n + 5);
                memcpy(wanted, plain, n);
                memcpy(wanted + n, ".tex", 5);
            } else if (pass == 1) {
                wanted = xstrdup(plain);
            }
            if (wanted == NULL) {
                continue;
            }
            char *match = casefold_match(wanted);
            if (match != NULL && read_file_source(s, match, data, length, disk_path, size_only)) {
                *found = match;
                match = NULL;
                ok = true;
            }
            free(match);
            free(wanted);
        }
    }
    free(plain);
    return ok;
}

/* The lookup of \\pdffilesize and friends: kpathsea's, as \\input does it. `found` receives the path (free it). `size_only`: the caller
 * uses whether a file is found and its length, not its bytes (5.60). */
bool find_input_file(TexState *s, const char *name, char **found, uint8_t **data, size_t *length, bool size_only) {
    StrBuf *b = sb_new(s);
    for (const char *p = name; *p; ++p) strbuf_append(b, (uint8_t)*p);
    const char *disk_path = NULL;
    bool ok = open_input_file(s, b, found, data, length, &disk_path, size_only, false);
    sb_free(s, b);
    return ok;
}

/* TeX's scan_file_name, with web2c's quotes and braced names. Appends the name to `out`. */
static void check_name_bytes(TexState *s, const StrBuf *out) {
    if (out->length && memchr(out->data, 0, out->length))
        tex_unsupported(s, "a file name containing a null character (names are kept as C strings)");
}

void scan_file_name(TexState *s, StrBuf *out) {
    bool quoted = false;
    bool open_quote = false;
    scan_file_name_quoted(s, out, &quoted, &open_quote);
}

/* scan_file_name, and whether the name had a quote in it (XeTeX's quoted_filename: \font looks for an OpenType font first then). */
void scan_file_name_quoted(TexState *s, StrBuf *out, bool *any_quote, bool *open_quote) {
    *any_quote = false;
    *open_quote = false;
    /* web2c keeps the command whose file name this is in warning_index while the name is scanned: when the file ends inside
     * a token list that is being absorbed (\\message\\input at the end of a file), the error names that command */
    NameId saved_warning = s->warning_index;
    s->warning_index = s->cur_cs;
    s->name_in_progress = true;
    /* web2c: expand, and remove spaces and \relax, before looking for a brace */
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
    back_input(s);
    if (s->cur_cmd == CAT_LEFT_BRACE) {
        TokList *l = scan_toks(s, false, true);
        StrBuf *text = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = text;
        token_show(s, l);
        s->capture = saved;
        toklist_release(l);
        bool quoted = false;
        for (size_t i = 0; i < text->length; ++i) {
            if (text->data[i] == '"') {
                quoted = !quoted;
                *any_quote = true;
            } else {
                strbuf_append(out, text->data[i]);
            }
        }
        *open_quote = quoted;
        sb_free(s, text);
        s->name_in_progress = false;
        s->warning_index = saved_warning;
        check_name_bytes(s, out);
        return;
    }
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER);
    bool quoted = false;
    for (;;) {
        if (s->cur_cmd > CAT_OTHER || s->cur_chr > max_char_code(s)) { back_input(s); break; }
        if (s->cur_chr == ' ' && !quoted) break;
        if (s->cur_chr == '"') {
            quoted = !quoted;
            *any_quote = true;
        } else if (s->unicode) {
            uint8_t bytes[4];
            int n = utf8_encode((uint32_t)s->cur_chr, bytes);
            for (int k = 0; k < n; ++k) strbuf_append(out, bytes[k]);
        } else strbuf_append(out, (uint8_t)s->cur_chr);
        get_x_token(s);
    }
    *open_quote = quoted;
    s->name_in_progress = false;
    s->warning_index = saved_warning;
    check_name_bytes(s, out);
}

/* Prints "(name", with the separating space TeX uses, and starts reading the file. */
void start_input(TexState *s) {
    StrBuf *name = sb_new(s);
    scan_file_name(s, name);
    char *found;
    uint8_t *data = NULL;
    size_t length = 0;
    const char *disk_path = NULL;
    if (!open_input_file(s, name, &found, &data, &length, &disk_path, true, true)) {
        print_nl(s, "! I can't find file `");
        print_text_codes(s, name->data, name->length);
        print_str(s, "'.");
        show_context(s);                    /* (pdfTeX shows it for a .tex file) */
        print_ln(s);
        print_str(s, "(Press Enter to retry, or Control-D to exit)");
        print_ln(s);
        print_nl(s, "Please type another input file name");
        s->failed = true;
        if (INTERACTION(s) < SCROLL_MODE) tex_fatal(s, "Emergency stop");
        print_str(s, ": ");
        /* the answer was read into the buffer (and was the end of the terminal): the line that asked for the file is gone */
        if (s->input_length > 0 && s->input[s->input_length - 1].kind == LV_FILE) {
            InputLevel *asking = &s->input[s->input_length - 1];
            asking->limit = -1;
            asking->loc = 0;
        }
        tex_fatal(s, "Emergency stop");
    }
    if (s->kind_from_files && !s->unicode && doc_kind_listed_file(found)) {
        /* an 8-bit document that loads a package needing a Unicode engine (loaded where the preamble's scan does not see it, by a class
         * or a package): the build is abandoned and made again as a Unicode document (dockind.h, core.c) */
        free(found);
        free(data);
        s->wants_unicode = true;
        s->failed = true;
        s->exit_status = 1;
        longjmp(s->jump, 1);
    }
    size_t shown = strlen(found);
    long columns = (long)shown;
    if (s->unicode) {
        columns = 0;                        /* (a Unicode document: the name is UTF-8, and a column is a character) */
        for (size_t i = 0; i < shown; ++i) {
            if (((uint8_t)found[i] & 0xC0) != 0x80) {
                columns += 1;
            }
        }
    }
    print_gap(s, (long)s->max_print_line - 2 - columns, INTERACTION(s) != BATCH_MODE);
    print_char(s, '(');
    ++s->open_parens;
    print_text_codes(s, (const uint8_t *)found, shown);
    /* the name goes into a pooled buffer first: opening the file reads its first line, and a positive \pausing can end the job there
     * (a fatal error, which frees the pooled buffers but not a plain allocation). The level is named by what it reads: a file from disk
     * by the path of its FILE cell, which is in the output directory when the file was found there (the recorder's frames, line marks
     * and file maps name a file so; record.c), any other by the name found. */
    StrBuf *path = sb_new(s);
    if (disk_path != NULL) {
        strbuf_append_text(path, disk_path);
    } else {
        strbuf_append_text(path, found);
    }
    strbuf_append(path, 0);
    free(found);
    mouth_open_file(s, (const char *)path->data, data, length, data);
    s->input_top->on_disk = disk_path != NULL;
    if (disk_path != NULL) {
        /* the lookup read the file's length alone: the unit reads its bytes when it ends, unless it ends before the first line */
        rec_file_opened(s, CELL(REGION_FILE, 2 * fpath_id(s, disk_path)));
    }
    sb_free(s, path);
    sb_free(s, name);
}

/* ---- \openin, \closein, \read ---- */

void open_close_in(TexState *s) {
    long c = s->cur_chr;
    long n = scan_four_bit_int(s);
    if (read_state(s, n) != READ_CLOSED) { set_read_content(s, n, 0); set_read_state(s, n, READ_CLOSED); }
    if (c != 0) {
        scan_optional_equals(s);
        StrBuf *name = sb_new(s);
        scan_file_name(s, name);
        char *found;
        uint8_t *data;
        size_t length;
        const char *disk_path = NULL;
        if (open_input_file(s, name, &found, &data, &length, &disk_path, false, true)) {
            free(found);
            set_read_content(s, n, blob_intern(s, data, length));
            free(data);
            set_read_position(s, n, 0);
            set_read_state(s, n, READ_JUST_OPEN);
        }
        sb_free(s, name);
    }
}

void read_toks(TexState *s, long n, NameId r, bool global, bool line_mode) {
    s->scanner_status = SCAN_DEFINING;
    s->warning_index = r;
    TokBuf *buf = tb_new(s);
    s->runaway_buffer = buf;
    tokbuf_push(buf, TOK_SPECIAL(SPEC_END_MATCH, 0));
    long m = (n < 0 || n > 15) ? 16 : n;
    long saved_align = s->align_state;
    s->align_state = 1000000;
    do {
        const uint8_t *line = (const uint8_t *)"";
        size_t length = 0;
        uint8_t *terminal = NULL;
        (void)terminal;
        if (m == 16 || read_state(s, m) == READ_CLOSED) {
            mouth_push_line(s, (const uint8_t *)"", 0, (int)m + 1);     /* TeX's level for the line to come: the context of the fatal error shows it */
            if (INTERACTION(s) > NONSTOP_MODE) {
                if (n < 0) { /* prompt_input("") */ }
                else {
                    print_ln(s);
                    print_cs_plain(s, r);
                    print_str(s, "=");
                    n = -1;
                }
                tex_fatal(s, "Emergency stop");     /* end of file on the terminal */
            }
            tex_fatal(s, "Emergency stop");         /* *** (cannot \read from terminal in nonstop modes) */
        } else {
            const Blob *rs = blob_get(s, read_content(s, m));
            size_t start, len;
            size_t position = read_position(s, m);
            if (read_state(s, m) == READ_JUST_OPEN) {
                if (split_line(rs->data, rs->length, &position, &start, &len)) {
                    set_read_state(s, m, READ_NORMAL);
                    set_read_position(s, m, position);
                    line = rs->data + start; length = len;
                } else { set_read_content(s, m, 0); set_read_state(s, m, READ_CLOSED); }
            } else {
                if (split_line(rs->data, rs->length, &position, &start, &len)) {
                    set_read_position(s, m, position);
                    line = rs->data + start; length = len;
                } else {
                    set_read_content(s, m, 0); set_read_state(s, m, READ_CLOSED);
                    if (s->align_state != 1000000) {
                        runaway(s);
                        print_err(s, "File ended within ");
                        print_esc_lit(s, "read");
                        s->align_state = 1000000;
                        error_end(s);
                    }
                }
            }
            mouth_push_line(s, line, length, (int)m + 1);
            /* the line is copied into the level, so the stream data may be freed above */
        }
        InputLevel *lv = &s->input[s->input_length - 1];
        if (line_mode) {
            while (lv->loc <= lv->limit) {
                long c = lv->line[lv->loc];
                int n = 1;
                if (s->unicode) {
                    c = (long)utf8_decode(lv->line + lv->loc, (size_t)(lv->limit + 4 - lv->loc), &n, NULL);
                }
                lv->loc += n;
                tokbuf_push(buf, c == ' ' ? TOK_CHAR(CAT_SPACER, ' ') : TOK_CHAR(CAT_OTHER, c));
            }
        } else {
            for (;;) {
                get_token(s);
                if (s->cur_tok == 0) break;
                if (s->align_state < 1000000) {
                    do get_token(s); while (s->cur_tok != 0);
                    s->align_state = 1000000;
                    break;
                }
                tokbuf_push(buf, s->cur_tok);
            }
        }
        mouth_pop_file(s);
    } while (s->align_state != 1000000);
    TokList *list = toklist_from_buf(buf);
    tb_free(s, buf);
    s->scanner_status = SCAN_NORMAL;
    s->align_state = saved_align;
    s->runaway_buffer = NULL;
    cs_define_tokens(s, r, list, 0, global);
}

/* ---- \scantokens ---- */

void scan_tokens(TexState *s) {
    TokBuf *text = tb_new(s);
    scan_general_text(s, text);
    StrBuf *str = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = str;
    show_token_list(s, text->data, text->length, 10000000);
    s->capture = saved;
    tb_free(s, text);
    long nl = (long)cell_get(s, CELL(REGION_INT, INT_NEWLINECHAR));
    size_t count = 0, capacity = 4;
    size_t *lens = xmalloc(capacity * sizeof *lens);
    size_t l = 0;
    while (l < str->length) {
        size_t m = l;
        while (l < str->length && (long)str->data[l] != nl) ++l;
        if (count == capacity) { capacity *= 2; lens = xrealloc(lens, capacity * sizeof *lens); }
        lens[count++] = l - m;
        if (l < str->length) ++l;
    }
    /* the data must be laid out line after line without the separators */
    uint8_t *data = xmalloc(str->length + 1);
    size_t out = 0;
    l = 0;
    for (size_t i = 0; i < count; ++i) {
        memcpy(data + out, str->data + l, lens[i]);
        out += lens[i];
        l += lens[i] + 1;
    }
    sb_free(s, str);
    int name_code = 18;
    if ((long)cell_get(s, CELL(REGION_INT, INT_TRACINGSCANTOKENS)) > 0) {
        print_gap(s, (long)s->max_print_line - 3, true);
        name_code = 19;
        print_str(s, "( ");
        ++s->open_parens;
    }
    mouth_push_pseudo(s, data, lens, count, name_code);
}

/* ---- \openout, \write, \closeout ---- */

/* Whether a document may write the file `path` (web2c's openout_any=p, pdfTeX's default): the name is relative, and no part of
 * it begins with a dot except "." itself, which rules out "..", so the file is below the directory the output goes to, and
 * rules out hidden files. A document is not to be trusted with more: it may come from someone else. */
static bool output_name_allowed(const char *path) {
    if (path[0] == '/') {
        return false;
    }
    const char *part = path;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t length;
        if (slash) {
            length = (size_t)(slash - part);
        } else {
            length = strlen(part);
        }
        bool is_dot = length == 1 && part[0] == '.';
        if (length > 0 && part[0] == '.' && !is_dot) {
            return false;
        }
        if (!slash) {
            return true;
        }
        part = slash + 1;
    }
}

/* Whether the directory `path` would be written in exists (under the output directory, or the working directory). The
 * files of a build are written when it ends; TeX finds out when the file is opened, and so does this. */
static bool output_directory_exists(TexState *s, const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) {
        return true;
    }
    if (s->shell_escape && s->output_dir == NULL) {
        /* a directory a shell command made or removed in this build (shell.c), and those it made or removed before in this build */
        size_t length = (size_t)(slash - path);
        char *directory = xmalloc(length + 1);
        memcpy(directory, path, length);
        directory[length] = 0;
        long v = vfile_find(s, directory);
        StageView staged;
        StageState state = stage_find(directory, &staged);
        free(directory);
        if (v >= 0) {
            return vfile_kind(s->vfiles[v].name) == VFILE_CMD_DIR_MADE;
        }
        switch (state) {
        case STAGE_NONE:
            break;
        case STAGE_PRESENT:
            return false;
        case STAGE_REMOVED:
            return false;
        case STAGE_DIR:
            return true;
        }
    }
    const char *base = s->output_dir;
    if (!base) {
        base = ".";
    }
    size_t dir_length = (size_t)(slash - path);
    size_t size = strlen(base) + 1 + dir_length + 1;
    char *directory = xmalloc(size);
    snprintf(directory, size, "%s/%.*s", base, (int)dir_length, path);
    struct stat st;
    bool exists = stat(directory, &st) == 0 && S_ISDIR(st.st_mode);
    free(directory);
    return exists;
}

/* TeX's prompt_file_name for a file that cannot be written: with no terminal to answer, the job ends. Does not return.
 * Takes the path (from xmalloc) and frees it once it is printed, since the job ends by a jump out of here. */
static void output_file_refused(TexState *s, char *path) {
    print_nl(s, "! I can't write on file `");
    for (const char *c = path; *c; ++c) {
        print_code(s, (uint8_t)*c);
    }
    print_str(s, "'.");
    free(path);
    show_context(s);
    print_ln(s);
    print_str(s, "(Press Enter to retry, or Control-D to exit; default file extension is `.tex')");
    print_ln(s);
    print_nl(s, "Please type another output file name");
    s->failed = true;
    if (INTERACTION(s) < SCROLL_MODE) {
        tex_fatal(s, "Emergency stop");
    }
    print_str(s, ": ");
    /* the answer was read into the buffer (and was the end of the terminal): the line that asked for the file is gone */
    if (s->input_length > 0 && s->input[s->input_length - 1].kind == LV_FILE) {
        InputLevel *asking = &s->input[s->input_length - 1];
        asking->limit = -1;
        asking->loc = 0;
    }
    tex_fatal(s, "Emergency stop");
}

static void vfile_open(TexState *s, long j, const StrBuf *name) {
    char *path = xmalloc(name->length + 5);
    memcpy(path, name->data, name->length);
    path[name->length] = 0;
    bool has_ext = false;
    for (size_t i = name->length; i-- > 0;) {
        if (name->data[i] == '.') { has_ext = true; break; }
        if (name->data[i] == '/') break;
    }
    if (!has_ext) memcpy(path + name->length, ".tex", 5);
    if (s->shell_escape && path[0] == '|') {
        free(path);
        tex_unsupported(s, "\\openout to a pipe (a name beginning with |) with --shell-escape");
    }
    if (!output_name_allowed(path) || !output_directory_exists(s, path)) {
        output_file_refused(s, path);       /* (the job ends; the path is freed there) */
    }
    /* a name of TeX's own that begins with a byte a shell command's virtual files begin with is marked as TeX's (VFileKind) */
    unsigned char first = (unsigned char)path[0];
    long index = -1;
    if (first >= 1 && first <= VFILE_ESCAPE) {
        size_t length = strlen(path);
        char *marked = xmalloc(length + 2);
        marked[0] = (char)VFILE_ESCAPE;
        memcpy(marked + 1, path, length + 1);
        index = vfile_create(s, marked);
        free(marked);
    } else {
        index = vfile_create(s, path);
    }
    free(path);
    set_write_vfile(s, j, index);
    set_write_open(s, j, true);
    if ((long)cell_get(s, CELL(REGION_INT, INT_TRACINGONLINE)) <= 0) {
        bool old = s->log_only;
        s->log_only = true;
        print_nl(s, "\\openout");
        print_int(s, j);
        print_str(s, " = `");
        print_text_codes(s, (const uint8_t *)vfile_path(s->vfiles[index].name), strlen(vfile_path(s->vfiles[index].name)));
        print_str(s, "'.");
        print_nl(s, "");
        print_ln(s);
        s->log_only = old;
    } else {
        print_nl(s, "\\openout");
        print_int(s, j);
        print_str(s, " = `");
        print_text_codes(s, (const uint8_t *)vfile_path(s->vfiles[index].name), strlen(vfile_path(s->vfiles[index].name)));
        print_str(s, "'.");
        print_nl(s, "");
        print_ln(s);
    }
}

/* Expands the tokens of a deferred \write (or a \special shipout, \pdfliteral shipout) as TeX does when the page is shipped:
 * they are put on the input behind a brace and read with full expansion, in a mode of "no mode". */
TokList *shipout_expand(TexState *s, TokList *tokens) {
    Token two_open = TOK_CHAR(CAT_LEFT_BRACE, '{'), two_close = TOK_CHAR(CAT_RIGHT_BRACE, '}');
    /* three lists, as TeX has them (the context lines of an error show the middle one as <write>) */
    Token closing[2] = {two_close, TOK_CS(s->frozen_end_write)};
    ins_list(s, toklist_new(closing, 2));
    begin_token_list(s, toklist_retain(tokens), TT_WRITE);
    ins_list(s, toklist_new(&two_open, 1));
    int old_mode = s->mode;
    s->mode = 0;
    NameId saved_cs = s->cur_cs;
    s->cur_cs = s->write_loc;
    TokList *expanded = scan_toks(s, false, true);
    s->cur_cs = saved_cs;
    get_token(s);
    if (s->cur_tok != TOK_CS(s->frozen_end_write)) {
        print_err(s, "Unbalanced write command");
        error_end(s);
        do get_token(s); while (s->cur_tok != TOK_CS(s->frozen_end_write));
    }
    s->mode = old_mode;
    pop_finished_levels(s);
    return expanded;
}

/* True when a shell command was stopped (shell_write): the caller frees what it holds and calls rec_shell_interrupted. */
static bool write_out(TexState *s, long j, TokList *tokens) {
    TokList *expanded = shipout_expand(s, tokens);
    if (j == 18) {
        bool stopped = shell_write(s, expanded);    /* (pdfTeX's shell escape, shell.c) */
        toklist_release(expanded);
        return stopped;
    }
    bool old_log_only = s->log_only;
    StrBuf *saved_target = s->write_target;
    long target_file = -1;
    size_t before = 0;
    if (j < 16 && write_open(s, j)) {
        target_file = write_vfile(s, j);
        before = s->vfiles[target_file].data.length;
        s->write_target = &s->vfiles[target_file].data;
    } else {
        if (j == 17) s->log_only = true;
        print_nl(s, "");
    }
    token_show(s, expanded);
    print_ln(s);
    s->write_target = saved_target;
    s->log_only = old_log_only;
    if (target_file >= 0) vfile_appended(s, target_file, before);
    toklist_release(expanded);
    return false;
}

/* What \shipout does for a whatsit that was queued by \write, \openout or \closeout (tex.web 1373). */
void out_what(TexState *s, Node *w) {
    switch (w->subtype) {
    case WS_WRITE: {
        bool stopped = write_out(s, w->a, w->toks);
        if (stopped) {
            rec_shell_interrupted(s);       /* (the node holds the tokens) */
        }
        break;
    }
    case WS_OPEN: {
        StrBuf *name = sb_new(s);
        for (const char *p = w->text; *p; ++p) strbuf_append(name, (uint8_t)*p);
        vfile_open(s, w->a, name);
        sb_free(s, name);
        break;
    }
    case WS_CLOSE:
        if (w->a < 16) set_write_open(s, w->a, false);
        break;
    default: break;
    }
}

/* pdfTeX's new_write_whatsit: a stream below 0 is the log (17), 18 the shell (\write18), any other above 15 the terminal and the log (16). */
static long write_stream_number(long value) {
    if (value < 0) {
        return 17;
    }
    if (value > 15 && value != 18) {
        return 16;
    }
    return value;
}

void do_extension(TexState *s) {
    long code = s->cur_chr;
    if (code >= 6) { pdf_extension(s, code); return; }
    if (code == 4) {                                     /* \immediate */
        get_x_token(s);
        if (s->cur_cmd == CMD_EXTENSION && s->cur_chr <= 2) {
            code = s->cur_chr;
            goto action;
        }
        if (s->cur_cmd == CMD_EXTENSION && s->cur_chr == 16) { pdf_obj_command(s, true); return; }
        if (s->cur_cmd == CMD_EXTENSION && s->cur_chr == 18) { pdf_xform_command(s, true); return; }
        if (s->cur_cmd == CMD_EXTENSION && s->cur_chr == 20) { pdf_ximage_command(s, true); return; }
        back_input(s);
        return;
    }
    if (code == 5) {                                     /* \setlanguage */
        if (abs(s->mode) != HMODE_ID) { report_illegal_case(s); return; }
        Node *w = node_new(&s->nodes, N_WHATSIT);
        w->subtype = WS_LANGUAGE;
        tail_append(s, w);
        scan_int(s);
        long l = s->cur_val <= 0 || s->cur_val > 255 ? 0 : s->cur_val;
        CURF(s)->clang = l;
        w->a = (int32_t)l;
        w->width = norm_min((long)cell_get(s, CELL(REGION_INT, INT_LEFTHYPHENMIN)));
        w->height = norm_min((long)cell_get(s, CELL(REGION_INT, INT_RIGHTHYPHENMIN)));
        return;
    }
    {
        /* a whatsit in the current list, shipped (executed) with a page */
        Node *w = node_new(&s->nodes, N_WHATSIT);
        w->subtype = code == 0 ? WS_OPEN : code == 1 ? WS_WRITE : code == 2 ? WS_CLOSE : WS_SPECIAL;
        tail_append(s, w);
        if (code == 3) {
            /* pdfTeX: \special shipout{...} keeps its tokens unexpanded until the page is shipped */
            NameId k3 = s->cur_cs;
            bool ship = scan_keyword(s, "shipout");
            s->cur_cs = k3;
            w->b = ship;
            w->toks = scan_toks(s, false, !ship);
            tail_refresh(s);
            return;
        }
        NameId k = s->cur_cs;
        if (code == 0) {
            w->a = (int32_t)scan_four_bit_int(s);
            scan_optional_equals(s);
            StrBuf *name = sb_new(s);
            scan_file_name(s, name);
            w->text = xmalloc(name->length + 1);
            if (name->length) memcpy(w->text, name->data, name->length);
            w->text[name->length] = 0;
            sb_free(s, name);
            tail_refresh(s);
            return;
        }
        scan_int(s);
        w->a = (int32_t)write_stream_number(s->cur_val);
        s->cur_cs = k;
        if (code == 1) w->toks = scan_toks(s, false, false);
        tail_refresh(s);
        return;
    }
action:
    switch (code) {
    case 0: {
        long j = scan_four_bit_int(s);
        scan_optional_equals(s);
        StrBuf *name = sb_new(s);
        scan_file_name(s, name);
        vfile_open(s, j, name);
        sb_free(s, name);
        break;
    }
    case 1: {
        NameId k = s->cur_cs;
        scan_int(s);
        long j = write_stream_number(s->cur_val);
        s->cur_cs = k;
        TokList *l = scan_toks(s, false, false);
        bool stopped = write_out(s, j, l);
        toklist_release(l);
        if (stopped) {
            rec_shell_interrupted(s);
        }
        break;
    }
    default: {
        scan_int(s);
        long j = write_stream_number(s->cur_val);
        if (j < 16) set_write_open(s, j, false);
        break;
    }
    }
}

/* Whether a later virtual file has the path of virtual file i (the later one is what is there). */
static bool flush_shadowed(const TexState *s, size_t i) {
    for (size_t k = i + 1; k < s->vfile_count; ++k) {
        if (strcmp(vfile_path(s->vfiles[k].name), vfile_path(s->vfiles[i].name)) == 0) {
            return true;
        }
    }
    return false;
}

static size_t path_depth(const char *path) {
    size_t depth = 1;
    for (const char *c = path; *c != 0; ++c) {
        if (*c == '/') {
            depth += 1;
        }
    }
    return depth;
}

/* Does what virtual file i says, at the end of a run without a recorder: the directories shell commands made (phase 0), the files written
 * (1), the files they removed (2), the directories they removed (3). */
static void flush_one(TexState *s, size_t i, int phase) {
    VFile *v = &s->vfiles[i];
    const char *name = vfile_path(v->name);
    char *path = xstrdup(name);
    if (s->output_dir) {
        free(path);
        path = xmalloc(strlen(s->output_dir) + strlen(name) + 2);
        sprintf(path, "%s/%s", s->output_dir, name);
    }
    VFileKind kind = vfile_kind(v->name);
    switch (kind) {
    case VFILE_TEX:
    case VFILE_CMD_WRITTEN:
        if (phase == 1) {
            FILE *f = fopen(path, "wb");
            if (f == NULL) {
                fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
            } else {
                if (v->data.length > 0 && fwrite(v->data.data, 1, v->data.length, f) != v->data.length) {
                    fprintf(stderr, "NuTeX: cannot write %s\n", path);
                }
                if (fclose(f) != 0) {
                    fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
                }
            }
        }
        break;
    case VFILE_CMD_REMOVED:
        if (phase == 2 && unlink(path) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", path, strerror(errno));
        }
        break;
    case VFILE_CMD_DIR_MADE:
        if (phase == 0 && mkdir(path, 0777) != 0 && errno != EEXIST) {
            fprintf(stderr, "NuTeX: cannot make the directory %s: %s\n", path, strerror(errno));
        }
        break;
    case VFILE_CMD_DIR_REMOVED:
        if (phase == 3 && rmdir(path) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove the directory %s: %s\n", path, strerror(errno));
        }
        break;
    }
    free(path);
}

/* Flushes every virtual output file to disk when the run ends (a run without a recorder: the others stage them, rec_build.c). */
void files_flush(TexState *s) {
    size_t deepest = 0;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        size_t depth = path_depth(vfile_path(s->vfiles[i].name));
        if (depth > deepest) {
            deepest = depth;
        }
    }
    for (size_t depth = 1; depth <= deepest; ++depth) {
        for (size_t i = 0; i < s->vfile_count; ++i) {
            if (!flush_shadowed(s, i) && path_depth(vfile_path(s->vfiles[i].name)) == depth) {
                flush_one(s, i, 0);
            }
        }
    }
    for (int phase = 1; phase <= 2; ++phase) {
        for (size_t i = 0; i < s->vfile_count; ++i) {
            if (!flush_shadowed(s, i)) {
                flush_one(s, i, phase);
            }
        }
    }
    for (size_t depth = deepest; depth >= 1; --depth) {
        for (size_t i = 0; i < s->vfile_count; ++i) {
            if (!flush_shadowed(s, i) && path_depth(vfile_path(s->vfiles[i].name)) == depth) {
                flush_one(s, i, 3);
            }
        }
    }
}

void files_free(TexState *s) {
    for (size_t i = 0; i < s->vfile_count; ++i) { free(s->vfiles[i].name); strbuf_free(&s->vfiles[i].data); }
    free(s->vfiles);
    tree_free(s->tree);
    tree_free(s->tfm_tree);
    tree_free(s->map_tree);
    tree_free(s->mf_trees[0]);
    tree_free(s->mf_trees[1]);
    for (size_t i = 0; i < 3; ++i) {
        tree_free(s->ot_trees[i]);
    }
    free(s->jobname);
    free(s->output_dir);
    for (size_t i = 0; i < s->nman; ++i) free(s->man[i].name);
    free(s->man);
    free(s->fmt_path);
    free(s->fmt_build_id);
    strbuf_free(&s->glyph_map);
}
