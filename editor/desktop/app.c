#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/pidfd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LIMIT (8 * 1024 * 1024)
#include "socket.h"
#define eq(a, b) (strcmp(a, b) == 0)
#define blob(id) extern const char id[], id##_end[]
blob(browser);
blob(renderer);
blob(gpu);
blob(network);
blob(nutex);
blob(preview);
blob(ui);
#define entry(name, id) {name, id, id##_end}

static const struct {
    const char *name, *start, *end;
} helpers[] = {entry("browser", browser), entry("nb-renderer", renderer), entry("nb-network", network),
               entry("nb-gpu", gpu),      entry("nutex", nutex),          entry("preview", preview)};
static char *runtime, *root, *folder, *document, *opened, *saved, *stem;
static volatile sig_atomic_t stopping;
static void stop(int sig) {
    stopping = sig;
}

static void replace(char **p, const char *s) {
    char *copy = g_strdup(s);
    g_free(*p);
    *p = copy;
}

static bool regular(const char *path) {
    struct stat st;
    return path && lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool unchanged(const char *path) {
    g_autofree char *real = realpath(path, NULL);
    return real && eq(real, path);
}

static bool clean(const char *s) {
    if (!g_utf8_validate(s, -1, NULL)) {
        return false;
    }
    for (; *s; s = g_utf8_next_char(s)) {
        if (g_unichar_iscntrl(g_utf8_get_char(s))) {
            return false;
        }
    }
    return true;
}

static bool source(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && (eq(ext, ".tex") || eq(ext, ".bib") || eq(ext, ".sty") || eq(ext, ".cls") ||
                   eq(ext, ".bst") || eq(ext, ".txt") || eq(ext, ".md"));
}

static char *load(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    char *buf = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= LIMIT) {
        *size = st.st_size;
        buf = g_malloc(*size + 1);
        buf[*size] = 0;
        for (size_t pos = 0; pos < *size;) {
            ssize_t n = read(fd, buf + pos, *size - pos);
            if (n <= 0) {
                g_clear_pointer(&buf, g_free);
                break;
            }
            pos += n;
        }
    }
    close(fd);
    return buf;
}

static char *text_file(const char *path) {
    size_t n;
    char *s = load(path, &n);
    if (s && !g_utf8_validate(s, n, NULL)) {
        g_free(s);
        return NULL;
    }
    return s;
}

static const char *list(GString *out) {
    if (!unchanged(folder)) {
        return "Folder moved";
    }
    g_autoptr(GDir) dir = g_dir_open(folder, 0, NULL);
    if (!dir) {
        return "Cannot read directory";
    }
    g_auto(GStrv) rows = NULL;
    GPtrArray *items = g_ptr_array_new();
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        if (*name == '.' || !clean(name)) {
            continue;
        }
        g_autofree char *path = g_build_filename(folder, name, NULL);
        struct stat st;
        if (lstat(path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            g_ptr_array_add(items, g_strconcat("d", name, NULL));
        } else if (S_ISREG(st.st_mode) && source(name)) {
            g_ptr_array_add(items, g_strconcat("f", name, NULL));
        }
    }
    g_ptr_array_sort_values(items, (GCompareFunc)strcmp);
    g_ptr_array_add(items, NULL);
    rows = (char **)g_ptr_array_free(items, FALSE);
    g_string_append_printf(out, "%s\n", folder);
    if (document) {
        g_string_append(out, document);
    }
    if (!eq(folder, root)) {
        g_string_append(out, "\nd..");
    }
    for (int i = 0; rows[i]; i++) {
        g_string_append_printf(out, "\n%s", rows[i]);
    }
    return NULL;
}

static const char *save(const char *data, GString *out) {
    if (!opened) {
        return "No file open";
    }
    if (!unchanged(opened)) {
        return "File moved";
    }
    g_autofree char *old = text_file(opened);
    if (!old || !eq(saved, old)) {
        return "File changed on disk. Your edits have not been saved.";
    }
    if (!eq(saved, data)) {
        struct stat st;
        if (lstat(opened, &st) || !S_ISREG(st.st_mode)) {
            return "File moved";
        }
        g_autofree char *tmp = g_strconcat(opened, ".XXXXXX", NULL);
        int fd = g_mkstemp(tmp);
        if (fd < 0) {
            return "Cannot create temporary file";
        }
        bool ok = write(fd, data, strlen(data)) == (ssize_t)strlen(data) &&
                  !fchmod(fd, st.st_mode & 0777) && !fsync(fd);
        if (close(fd) || !ok || rename(tmp, opened)) {
            unlink(tmp);
            return "Cannot save file";
        }
        replace(&saved, data);
    }
    g_string_append(out, "Saved");
    return NULL;
}

// A compiler owns its font numbering and at most one unsaved overlay.
static struct {
    pid_t pid;
    FILE *in;
    int out;
    char buffer[8192];
    size_t used;
    char *overlay;
    unsigned epoch;
    GHashTable *fonts;
} compiler;
static void finish(pid_t pid) {
    int status;
    for (int i = 0; i < 50; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            return;
        }
        g_usleep(10000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

static GSubprocess *worker;
static guint32 serial;

static void drop_worker(void) {
    if (worker) {
        g_subprocess_force_exit(worker);
        g_subprocess_wait(worker, NULL, NULL);
        g_clear_object(&worker);
    }
}

static void shutdown_compiler(void) {
    drop_worker();
    if (!compiler.pid) {
        return;
    }
    if (compiler.in) {
        fputs("quit\n", compiler.in);
        fclose(compiler.in);
    }
    close(compiler.out);
    finish(compiler.pid);
    compiler.pid = 0;
    g_clear_pointer(&compiler.overlay, g_free);
    g_clear_pointer(&compiler.fonts, g_hash_table_unref);
}

static void set_main(const char *path) {
    shutdown_compiler();
    replace(&document, path);
    g_free(stem);
    stem = g_strndup(path, strlen(path) - 4);
}

static bool draft = true;

static bool launch(const char *dir) {
    g_autofree char *exe = g_build_filename(runtime, "nutex", NULL);
    g_autofree char *name = g_strconcat("./", strrchr(document, '/') + 1, NULL);
    char *args[] = {exe,  "serve", "--interrupt-on-input", "--no-session", "--build-timeout", "60000",
                    draft ? "--draft" : name, draft ? name : NULL, NULL};
    int in, out;
    if (!g_spawn_async_with_pipes(dir, args, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_CLOEXEC_PIPES,
                                  NULL, NULL, &compiler.pid, &in, &out, NULL, NULL)) {
        return false;
    }
    compiler.epoch++;
    compiler.fonts = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    compiler.in = fdopen(in, "w");
    compiler.out = out;
    compiler.used = 0;
    if (!compiler.in) {
        close(in);
        shutdown_compiler();
        return false;
    }
    return true;
}
struct View {
    unsigned first, last;
    bool glyph[32], keep, success, marked;
    unsigned pixels, base;
    unsigned line, column, target, x, y, size, underline;
    bool cancel;
};
static void nudge(struct View *v, char kind, unsigned id);
static void word(GString *out, guint32 n);

// Only poll for cancellation while a live build is in flight. An empty
// request wakes --interrupt-on-input without adding a reply to the pipe.
static bool next_line(char *line, struct View *v, bool building) {
    while (!stopping) {
        char *end = memchr(compiler.buffer, '\n', compiler.used);
        if (end) {
            size_t n = end - compiler.buffer + 1;
            memcpy(line, compiler.buffer, n);
            line[n] = 0;
            compiler.used -= n;
            memmove(compiler.buffer, end + 1, compiler.used);
            return true;
        }
        if (building && v->pixels && !v->cancel) {
            struct pollfd fds[] = {{compiler.out, POLLIN, 0}, {channel, POLLIN, 0}};
            if (poll(fds, 2, -1) < 0) {
                return false;
            }
            if (fds[1].revents) {
                v->cancel = true;
                if (fputs("\n", compiler.in) < 0 || fflush(compiler.in)) {
                    return false;
                }
            }
        }
        ssize_t n =
            read(compiler.out, compiler.buffer + compiler.used, sizeof compiler.buffer - compiler.used);
        if (n <= 0) {
            return false;
        }
        compiler.used += n;
    }
    return false;
}

static bool reply(const char *prefix, struct View *v) {
    if (fflush(compiler.in)) {
        return false;
    }
    char line[sizeof compiler.buffer + 1];
    while (next_line(line, v, eq(prefix, "build status="))) {
        if (!strchr(line, '\n') || g_str_has_prefix(line, "error ")) {
            return false;
        }
        if (g_str_has_prefix(line, prefix)) {
            v->marked = draft && g_str_has_prefix(line, "build status=1 committed=1");
            v->success = v->marked || g_str_has_prefix(line, "build status=0 committed=1");
            return true;
        }
        unsigned id;
        bool glyph = g_str_has_prefix(line, "glyphs n=");
        char key[33];
        if (sscanf(line, "font id=%9u key=%32[0-9a-f]", &id, key) == 2) {
            g_hash_table_replace(compiler.fonts, GUINT_TO_POINTER(id), g_strdup(key));
            nudge(v, 'F', id);
        } else if (sscanf(line, "glyphs n=%9u", &id) == 1 || sscanf(line, "page n=%9u", &id) == 1) {
            if (v->first && id >= v->first && id <= v->last) {
                v->glyph[id - v->first] = glyph;
                if (glyph) {
                    nudge(v, 'G', id);
                } else {
                    nudge(v, 'P', id);
                }
            }
        } else if (g_str_has_prefix(line, "pages keep=")) {
            v->keep = g_str_has_prefix(line, "pages keep=1");
        }
    }
    return false;
}

// Resolve against the last committed PDF before asking for the next build.
// Check again after commit: inserting a line can move the caret across a break.
static bool locate(const char *name, struct View *v, bool before) {
    if (!v->line || !name) {
        return true;
    }
    char answer[sizeof compiler.buffer + 1];
    if (fprintf(compiler.in, "sync %s %u %u\n", name, v->line, v->column) < 0 || fflush(compiler.in) ||
        !next_line(answer, v, false)) {
        return false;
    }
    unsigned page;
    double x, y;
    if (sscanf(answer, "sync page=%5u x=%lf y=%lf", &page, &x, &y) != 3 || !page || page > 65535 ||
        !(x >= 0 && x < 1000000 && y >= 0 && y < 1000000)) {
        return g_str_has_prefix(answer, "sync ") || g_str_has_prefix(answer, "error sync");
    }
    // Math and other runs without a glyph column have a bounding box.
    unsigned underline = 0;
    double caret, base, size;
    if (sscanf(answer, "sync page=%*u x=%*f y=%*f w=%*f h=%*f col=%*u caret=%lf base=%lf size=%lf",
               &caret, &base, &size) == 3 && caret >= 0 && caret < 1000000 &&
        base >= 0 && base < 1000000 && size > 0 && size < 10000) {
        x = caret;
        y = base;
    } else {
        double width, height;
        if (sscanf(answer, "sync page=%*u x=%*f y=%*f w=%lf h=%lf", &width, &height) != 2 ||
            !(width > 0 && width < 1000000 && height >= 0 && height < 1000000)) {
            return true;
        }
        size = 0;
        y += height;
        underline = width * 100 + .5;
    }
    unsigned left = x * 100 + .5, top = y * 100 + .5, em = size * 100 + .5;
    if (v->target == page && v->x == left && v->y == top && v->size == em && v->underline == underline) {
        return true;
    }
    v->target = page;
    v->x = left;
    v->y = top;
    v->size = em;
    v->underline = underline;
    if (!v->first) {
        return true; // Read-only caret query, no live frame.
    }
    if (before && (page < v->first || page > v->last)) {
        unsigned ahead = MAX(1u, v->last - v->first);
        v->first = page;
        v->last = MIN(65535u, page + ahead);
        v->base = 0;
    }
    g_autoptr(GString) msg = g_string_new("S");
    word(msg, compiler.epoch);
    word(msg, page);
    word(msg, left);
    word(msg, top);
    word(msg, v->first);
    word(msg, v->last);
    word(msg, em);
    word(msg, underline);
    frame(msg);
    return true;
}

static bool rebuild(const char *dir, const char *name, const char *data, struct View *v) {
    if (!compiler.pid) {
        if (!launch(dir) || !reply("build status=", v)) {
            return false;
        }
        if (!name) {
            return true;
        }
    }
    FILE *in = compiler.in;
    if (compiler.overlay && (!name || !eq(name, compiler.overlay))) {
        if (fprintf(in, "drop %s\n", compiler.overlay) < 0 || !reply("drop file=", v)) {
            return false;
        }
        g_clear_pointer(&compiler.overlay, g_free);
    }
    if (name) {
        if (fprintf(in, "put %s %zu\n%s", name, strlen(data), data) < 0 || !reply("put length=", v)) {
            return false;
        }
        replace(&compiler.overlay, name);
    }
    if (!locate(name, v, true)) {
        return false;
    }
    if (v->first &&
        (fprintf(in, "view %u %u glyphs\n", v->first, v->last) < 0 || !reply("view first=", v))) {
        return false;
    }
    if (fputs("build\n", in) < 0 || !reply("build status=", v)) {
        return false;
    }
    if (v->success && !v->cancel) {
        return locate(name, v, false);
    }
    return true;
}

static bool render(GString *out, const char *page, const char *width) {
    if (!stem) {
        return false;
    }
    g_autofree char *pdf = g_strconcat(stem, ".pdf", NULL);
    if (!regular(pdf) || !unchanged(pdf)) {
        return false;
    }
    g_autofree char *exe = g_build_filename(runtime, "preview", NULL);
    g_autoptr(GSubprocess) child =
        g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL, exe, pdf, page, width, NULL);
    g_autoptr(GBytes) bytes = NULL;
    if (!child || !g_subprocess_communicate(child, NULL, NULL, &bytes, NULL, NULL) ||
        !g_subprocess_get_successful(child)) {
        return false;
    }
    g_string_append_len(out, g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
    return true;
}

static void word(GString *out, guint32 n) {
    n = GUINT32_TO_LE(n);
    g_string_append_len(out, (char *)&n, 4);
}
// Never open a pathname supplied by a compiler reply.
static bool record(GString *out, unsigned id, bool font) {
    const char *kind = "glyphs", *magic = "NUGP";
    if (font) {
        kind = "font";
        magic = "NUGF";
    }
    g_autofree char *path = g_strdup_printf("%s.%s-%u.bin", stem, kind, id);
    size_t n;
    g_autofree char *bytes = load(path, &n);
    if (!bytes || n < 4 || memcmp(bytes, magic, 4)) {
        return false;
    }
    if (font) {
        const char *key = g_hash_table_lookup(compiler.fonts, GUINT_TO_POINTER(id));
        g_autofree char *actual = g_compute_checksum_for_data(G_CHECKSUM_MD5, (const guchar *)bytes, n);
        if (!key || !eq(actual, key)) {
            return false;
        }
    } else {
        word(out, id);
        word(out, n);
    }
    g_string_append_len(out, bytes, n);
    return true;
}

// The live worker is started only for pages without a glyph representation.
// Keep raster traffic bounded at high zoom; large pages use the normal PNG path.
static bool raster(GString *msg, struct View *v, unsigned id) {
    g_autofree char *path = g_strdup_printf("%s.page-%u.pdf", stem, id);
    if (!regular(path) || !unchanged(path)) {
        return false;
    }
    if (!worker) {
        g_autofree char *exe = g_build_filename(runtime, "preview", NULL);
        worker = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE, NULL,
                                  exe, stem, "live", NULL);
        if (!worker) {
            return false;
        }
    }
    serial++;
    if (!serial) {
        serial++;
    }
    GInputStream *in = g_subprocess_get_stdout_pipe(worker);
    GOutputStream *out = g_subprocess_get_stdin_pipe(worker);
    unsigned base = 0;
    if (id == v->first) {
        base = v->base;
    }
    guint32 header[4];
    gsize got;
    if (!g_output_stream_printf(out, NULL, NULL, NULL, "%u %u %u %u\n", id, v->pixels, base, serial) ||
        !g_input_stream_read_all(in, header, sizeof header, &got, NULL, NULL) || got != sizeof header) {
        return false;
    }
    unsigned w = GUINT32_FROM_LE(header[0]), h = GUINT32_FROM_LE(header[1]);
    unsigned first = GUINT32_FROM_LE(header[2]), end = GUINT32_FROM_LE(header[3]);
    if (!w || w > 3072 || !h || h > 4096 || first > end || end > h || w * h > LIMIT / 4) {
        return false;
    }
    word(msg, serial);
    g_string_append_len(msg, (char *)header, sizeof header);
    size_t start = msg->len, bytes = w * (end - first) * 4;
    g_string_set_size(msg, start + bytes);
    return g_input_stream_read_all(in, msg->str + start, bytes, &got, NULL, NULL) && got == bytes;
}

// A single request at a time: zero or more font/glyph/raster frames, then
// K (keep), R (reload the committed PDF) or E (roll back a failed build).
static void nudge(struct View *v, char kind, unsigned id) {
    if (!v->pixels || (v->cancel && kind != 'F') || channel < 0) {
        return;
    }
    g_autoptr(GString) msg = g_string_new(NULL);
    g_string_append_c(msg, kind);
    word(msg, compiler.epoch);
    if (kind == 'P') {
        word(msg, id);
        if (!raster(msg, v, id)) {
            drop_worker();
            g_string_truncate(msg, 9);
        }
    } else {
        if (kind == 'F') {
            word(msg, id);
        }
        if (!record(msg, id, kind == 'F')) {
            g_string_truncate(msg, 5);
            word(msg, id);
        }
    }
    frame(msg);
}

static const char *build(const char *data, struct View *v, GString *out) {
    if (!document) {
        return "Choose a main .tex file first";
    }
    if (!regular(document) || !unchanged(document)) {
        return "Main file moved";
    }
    g_autofree char *dir = g_path_get_dirname(document);
    g_autofree char *prefix = g_build_filename(dir, "/", NULL);
    const char *name = NULL;
    if (data) {
        if (!opened || !g_str_has_prefix(opened, prefix)) {
            return "Edit a file inside the main document folder";
        }
        name = opened + strlen(prefix);
        if (strlen(name) > 200 || strchr(name, ' ')) {
            return "Live preview requires short file names without spaces";
        }
    }
    gint64 start = g_get_monotonic_time();
    if (!rebuild(dir, name, data, v)) {
        shutdown_compiler();
        return "Compiler stopped. Check the TeX installation.";
    }
    if (v->cancel && !v->success) {
        return "Interrupted";
    }
    if (!v->success) {
        g_autofree char *path = g_strconcat(stem, ".log.failed", NULL);
        g_autofree char *log = text_file(path);
        if (log) {
            for (char *p = log; p;) {
                if (*p == '!') {
                    g_string_append_len(out, p, strcspn(p, "\r\n"));
                    return "";
                }
                p = strchr(p, '\n');
                if (p) {
                    p++;
                }
            }
        }
        return "Build failed; see .log.failed";
    }
    g_autoptr(GString) sizes = g_string_new(NULL);
    g_string_printf(sizes, "Built in %.1f ms%s\n", (g_get_monotonic_time() - start) / 1000.0,
                    v->marked ? " · Draft: undefined command" : "");
    if (v->pixels) {
        g_string_append(out, sizes->str);
        return NULL;
    }
    const char *mode = "sizes";
    if (v->first) {
        mode = "metrics";
    }
    if (!render(sizes, mode, NULL)) {
        return "Cannot read PDF page sizes";
    }
    if (v->first) {
        word(out, compiler.epoch);
        word(out, sizes->len);
    }
    g_string_append_len(out, sizes->str, sizes->len);
    if (v->keep && v->first) {
        for (unsigned i = v->first; i <= v->last && out->len < LIMIT; i++) {
            if (v->glyph[i - v->first]) {
                record(out, i, false);
            }
        }
    }
    return NULL;
}

static void live_request(void) {
    g_autofree char *request = request_frame();
    if (!request) {
        disconnect_live();
        return;
    }
    if (eq(request, "!")) {
        return;
    }
    struct View v = {0};
    char *body = strchr(request, '\n');
    if (!body || body - request > 60 || strlen(body + 1) > LIMIT) {
        disconnect_live();
        return;
    }
    *body++ = 0;
    int fields = sscanf(request, "%5u %5u %4u %10u %8u %8u", &v.first, &v.last, &v.pixels, &v.base,
                        &v.line, &v.column);
    if ((fields != 4 && fields != 6) || !v.first || v.line > LIMIT + 1 || v.column > LIMIT ||
        v.last > 65535 || v.last < v.first || v.last - v.first >= 32 || v.pixels < 64 ||
        v.pixels > 3072) {
        disconnect_live();
        return;
    }
    g_autoptr(GString) msg = g_string_new(NULL);
    const char *err = build(body, &v, msg);
    if (err) {
        if (*err) {
            g_string_assign(msg, err);
        }
        g_string_prepend_c(msg, 'E');
    } else if (v.keep && !v.cancel) {
        g_string_prepend_c(msg, 'K');
    } else {
        g_string_prepend_c(msg, 'R');
    }
    frame(msg);
}

// Resolve a preview click against the resident compiler's committed pages.
// Return a project-relative name; the normal directory/open checks still apply.
static const char *reverse_sync(const char *data, GString *out) {
    unsigned page, x, y;
    char extra;
    if (sscanf(data, "%5u %9u %9u %c", &page, &x, &y, &extra) != 3 || !page || page > 65535 ||
        x >= 100000000 || y >= 100000000) {
        return "Invalid page position";
    }
    if (!compiler.pid || !document) {
        return "Build the PDF first";
    }
    char answer[sizeof compiler.buffer + 1];
    if (fprintf(compiler.in, "sync page %u %u.%02u %u.%02u\n", page, x / 100, x % 100, y / 100, y % 100) < 0 ||
        fflush(compiler.in) || !next_line(answer, NULL, false)) {
        shutdown_compiler();
        return "Source lookup failed";
    }
    unsigned line, column = 0;
    char *name = strstr(answer, " file=");
    if (!name || sscanf(answer, "sync line=%9u col=%9u", &line, &column) < 1 || !line) {
        return "No source location here";
    }
    name += 6;
    name[strcspn(name, "\r\n")] = 0;
    g_autofree char *dir = g_path_get_dirname(document);
    g_autofree char *path = g_canonicalize_filename(name, dir);
    g_autofree char *prefix = g_build_filename(root, "/", NULL);
    if (!g_str_has_prefix(path, prefix) || !clean(path) || !source(path) || !regular(path) || !unchanged(path)) {
        return "Not a project source file";
    }
    g_string_printf(out, "%u %u\n%s", line, column, path + strlen(prefix));
    return NULL;
}

// A second app window shares this launcher and its compiler, not the source
// buffer. Only the editor opens files, builds, and handles reverse jumps.
static pid_t viewer;
static char *viewer_url, *preview_state, *jump;

static bool viewer_open(void) {
    if (viewer && waitpid(viewer, NULL, WNOHANG) == viewer) {
        viewer = 0;
    }
    return viewer != 0;
}

static void dock(void) {
    if (viewer_open()) {
        kill(viewer, SIGTERM);
        finish(viewer);
        viewer = 0;
    }
    g_clear_pointer(&preview_state, g_free);
    g_clear_pointer(&jump, g_free);
}

static const char *preferences(const char *data, GString *out) {
    g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "nutex-editor", NULL);
    g_autofree char *path = g_build_filename(dir, "settings", NULL);
    g_autofree char *saved_settings = *data ? NULL : text_file(path);
    const char *value = *data ? data : saved_settings;
    unsigned theme, vim, split, palette, size, lines, follow, blink;
    char extra;
    if (!value) {
        return NULL;
    }
    // Accept the original three-field settings as well as the extended form.
    if (sscanf(value, "%1u %1u %2u %c", &theme, &vim, &split, &extra) == 3 &&
        theme <= 3 && vim <= 1 && split >= 20 && split <= 80) {
        g_string_printf(out, "%u %u %u", theme, vim, split);
    } else if (sscanf(value, "%1u %1u %2u %1u %2u %1u %1u %1u %c", &theme, &vim, &split, &palette,
                      &size, &lines, &follow, &blink, &extra) == 8 && theme <= 3 && vim <= 1 &&
               split >= 20 && split <= 80 && palette <= 3 && size >= 10 && size <= 32 &&
               lines <= 1 && follow <= 1 && blink <= 1) {
        g_string_printf(out, "%u %u %u %u %u %u %u %u", theme, vim, split, palette, size, lines, follow, blink);
    } else {
        return *data ? "Invalid settings" : NULL;
    }
    if (*data && (g_mkdir_with_parents(dir, 0700) ||
                  !g_file_set_contents_full(path, out->str, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))) {
        return "Cannot save settings";
    }
    return NULL;
}

static const char *action(char *op, const char *data, GString *out, const char **mime) {
    if (eq(op, "settings")) {
        return preferences(data, out);
    }
    if (eq(op, "detach")) {
        if (!viewer_open()) {
            dock();
            g_autofree char *exe = g_build_filename(runtime, "browser", NULL);
            char *args[] = {exe, "--app", viewer_url, NULL};
            if (!g_spawn_async(NULL, args, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &viewer, NULL)) {
                return "Cannot open PDF window";
            }
        }
        return NULL;
    }
    if (eq(op, "dock")) {
        dock();
        return NULL;
    }
    if (eq(op, "publish")) {
        if (!viewer_open()) {
            g_string_append(out, "closed");
        } else if (strlen(data) < 512) {
            if (!preview_state || !eq(preview_state, data)) {
                replace(&preview_state, data);
            }
            if (jump) {
                g_string_append(out, jump);
                g_clear_pointer(&jump, g_free);
            }
        }
        return NULL;
    }
    if (eq(op, "preview")) {
        if (preview_state && !eq(data, preview_state)) {
            g_string_append(out, preview_state);
        }
        return NULL;
    }
    if (eq(op, "jump")) {
        if (viewer_open() && strlen(data) < 64) {
            replace(&jump, data);
        }
        return NULL;
    }
    if (eq(op, "reverse")) {
        return reverse_sync(data, out);
    }
    if (eq(op, "draft")) {
        if (!eq(data, "on") && !eq(data, "off")) {
            return "Expected on or off";
        }
        if (draft != eq(data, "on")) {
            shutdown_compiler();
            draft = !draft;
        }
        return NULL;
    }
    if (eq(op, "caret")) {
        struct View point = {0};
        if (sscanf(data, "%8u %8u", &point.line, &point.column) != 2 || !point.line ||
            point.line > LIMIT + 1 || point.column > LIMIT) {
            return "Invalid caret";
        }
        if (!compiler.pid || !document || !opened) {
            return NULL;
        }
        g_autofree char *dir = g_path_get_dirname(document);
        g_autofree char *prefix = g_build_filename(dir, "/", NULL);
        if (!g_str_has_prefix(opened, prefix)) {
            return NULL;
        }
        const char *name = opened + strlen(prefix);
        if (strlen(name) > 200 || strchr(name, ' ')) {
            return NULL;
        }
        if (!locate(name, &point, false)) {
            shutdown_compiler();
            return "Caret sync failed";
        }
        if (point.target) {
            g_string_printf(out, "%u %u %u %u %u", point.target, point.x, point.y, point.size, point.underline);
        }
        return NULL;
    }
    if (eq(op, "sizes")) {
        if (!render(out, "metrics", NULL)) {
            return "Cannot read PDF page sizes";
        }
        return NULL;
    }
    if (eq(op, "list")) {
        return list(out);
    }
    if (eq(op, "save")) {
        return save(data, out);
    }
    if (eq(op, "main")) {
        if (!opened || !g_str_has_suffix(opened, ".tex")) {
            return "Select a .tex file";
        }
        set_main(opened);
        return list(out);
    }
    char *query = strchr(op, '?');
    struct View v = {0};
    if (query) {
        *query++ = 0;
        if (sscanf(query, "first=%7u&last=%7u", &v.first, &v.last) != 2 || !v.first || v.last > 65535 ||
            v.last < v.first || v.last - v.first >= 32) {
            return "Invalid viewport";
        }
        *mime = "application/octet-stream";
    }
    if (eq(op, "build")) {
        return build(NULL, &v, out);
    }
    if (eq(op, "live")) {
        return build(data, &v, out);
    }
    g_autofree char *path = NULL;
    if (eq(op, "start")) {
        if (!document) {
            return NULL;
        }
        path = g_strdup(document);
    } else if (eq(op, "dir") && eq(data, "..")) {
        if (eq(folder, root)) {
            return "Outside project";
        }
        path = g_path_get_dirname(folder);
    } else {
        if (!*data || *data == '.' || strchr(data, '/') || !clean(data) || !unchanged(folder)) {
            return "Invalid name";
        }
        path = g_build_filename(folder, data, NULL);
    }
    if (eq(op, "dir")) {
        if (!unchanged(path) || !g_file_test(path, G_FILE_TEST_IS_DIR)) {
            return "Invalid directory";
        }
        replace(&folder, path);
        return list(out);
    }
    if (!source(path)) {
        return "Use a .tex, .bib or text file";
    }
    if (eq(op, "new")) {
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0666);
        if (fd < 0 || close(fd)) {
            return "Cannot create file";
        }
    } else if (!eq(op, "open") && !eq(op, "start")) {
        return "Unknown action";
    }
    if (!unchanged(path)) {
        return "File moved";
    }
    g_autofree char *text = text_file(path);
    if (!text) {
        return "Expected UTF-8 text (8 MiB limit)";
    }
    replace(&opened, path);
    replace(&saved, text);
    g_string_printf(out, "%s\n%s", opened, text);
    return NULL;
}

static const char *get(const char *op, GString *out, const char **mime) {
    if (!*op || eq(op, "?viewer")) {
        *mime = "text/html; charset=utf-8";
        g_string_append_len(out, ui, ui_end - ui);
        return NULL;
    }
    unsigned id, epoch, w = 1250;
    if (sscanf(op, "font/%9u/%9u", &epoch, &id) == 2 && compiler.pid && epoch == compiler.epoch &&
        g_hash_table_contains(compiler.fonts, GUINT_TO_POINTER(id)) && unchanged(document) &&
        record(out, id, true)) {
        *mime = "application/octet-stream";
        return NULL;
    }
    if (sscanf(op, "page/%7u?w=%6u", &id, &w) >= 1 && id && id <= 65535) {
        char page[16], width[16];
        snprintf(page, sizeof page, "%u", id);
        snprintf(width, sizeof width, "%u", CLAMP(w, 64, 3072));
        if (render(out, page, width)) {
            *mime = "image/png";
            return NULL;
        }
    }
    return "Not found";
}

static void handle(int fd, const char *host, const char *prefix) {
    struct timeval timeout = {5, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)) {
        return;
    }
    char header[16385];
    size_t used = 0;
    while (used < sizeof header - 1) {
        ssize_t n = recv(fd, header + used, sizeof header - 1 - used, 0);
        if (n <= 0) {
            return;
        }
        used += n;
        header[used] = 0;
        if (strstr(header, "\r\n\r\n")) {
            break;
        }
    }
    char *body = strstr(header, "\r\n\r\n");
    if (!body) {
        return;
    }
    *body = 0;
    body += 4;
    g_auto(GStrv) rows = g_strsplit(header, "\r\n", -1);
    if (!rows[0]) {
        return;
    }
    g_auto(GStrv) req = g_strsplit(rows[0], " ", 3);
    if (g_strv_length(req) != 3 || !g_str_has_prefix(req[1], prefix)) {
        return;
    }
    bool valid = false, have_length = false, origin = false, websocket = false, version = false;
    const char *key = NULL;
    guint64 len = 0;
    for (int i = 1; rows[i]; i++) {
        char *value = strchr(rows[i], ':');
        if (!value) {
            return;
        }
        *value++ = 0;
        g_strstrip(value);
        if (!g_ascii_strcasecmp(rows[i], "host")) {
            if (valid || !eq(value, host)) {
                return;
            }
            valid = true;
        } else if (!g_ascii_strcasecmp(rows[i], "origin")) {
            origin = true;
            if (!g_str_has_prefix(value, "http://") || !eq(value + 7, host)) {
                return;
            }
        } else if (!g_ascii_strcasecmp(rows[i], "upgrade")) {
            websocket = !g_ascii_strcasecmp(value, "websocket");
        } else if (!g_ascii_strcasecmp(rows[i], "sec-websocket-key")) {
            key = value;
        } else if (!g_ascii_strcasecmp(rows[i], "sec-websocket-version")) {
            version = eq(value, "13");
        } else if (!g_ascii_strcasecmp(rows[i], "transfer-encoding")) {
            return;
        } else if (!g_ascii_strcasecmp(rows[i], "content-length")) {
            if (have_length || !g_ascii_string_to_unsigned(value, 10, 0, G_MAXUINT64, &len, NULL)) {
                return;
            }
            have_length = true;
        }
    }
    if (!valid) {
        return;
    }
    g_autoptr(GString) out = g_string_new(NULL);
    const char *mime = "text/plain; charset=utf-8", *error = "Unknown request", *status = "200 OK";
    char *op = req[1] + strlen(prefix);
    if (eq(req[0], "GET")) {
        if (eq(op, "nudge") && origin && websocket && version && !len) {
            upgrade(fd, key);
            return;
        }
        error = get(op, out, &mime);
    } else if (len > LIMIT) {
        error = "File exceeds 8 MiB";
    } else if (eq(req[0], "POST")) {
        size_t got = used - (body - header);
        if (got > len) {
            return;
        }
        g_autofree char *data = g_malloc(len + 1);
        memcpy(data, body, got);
        data[len] = 0;
        if (got < len && recv(fd, data + got, len - got, MSG_WAITALL) != (ssize_t)(len - got)) {
            return;
        }
        if (!g_utf8_validate(data, len, NULL)) {
            error = "UTF-8 required";
        } else {
            error = action(op, data, out, &mime);
        }
    }
    if (error) {
        status = "400 Bad Request";
        mime = "text/plain; charset=utf-8";
        if (*error) {
            g_string_assign(out, error);
        }
    }
    if (dprintf(fd,
                "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: "
                "close\r\nCache-Control: no-store\r\nReferrer-Policy: "
                "no-referrer\r\nContent-Security-Policy: default-src 'self'; connect-src 'self' "
                "ws://%s; script-src "
                "'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'\r\n\r\n",
                status, mime, out->len, host) < 0) {
        return;
    }
    for (size_t pos = 0; pos < out->len;) {
        ssize_t n = send(fd, out->str + pos, out->len - pos, 0);
        if (n <= 0) {
            return;
        }
        pos += n;
    }
}

static void cleanup(void) {
    dock();
    g_free(viewer_url);
    shutdown_compiler();
    for (size_t i = 0; i < G_N_ELEMENTS(helpers); i++) {
        g_autofree char *p = g_build_filename(runtime, helpers[i].name, NULL);
        unlink(p);
    }
    rmdir(runtime);
}

static bool unpack(void) {
    runtime = g_build_filename(g_get_user_cache_dir(), "nutex-editor", "run-XXXXXX", NULL);
    g_autofree char *parent = g_path_get_dirname(runtime);
    if (g_mkdir_with_parents(parent, 0700) || !g_mkdtemp(runtime)) {
        return false;
    }
    atexit(cleanup);
    // Only the short-lived extractor faults the embedded executables into RAM.
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (!pid) {
        if (chdir(runtime)) {
            _exit(1);
        }
        for (size_t i = 0; i < G_N_ELEMENTS(helpers); i++) {
            int fd = open(helpers[i].name, O_WRONLY | O_CREAT | O_EXCL, 0700);
            ssize_t len = helpers[i].end - helpers[i].start;
            if (fd < 0 || write(fd, helpers[i].start, len) != len || close(fd)) {
                _exit(1);
            }
        }
        _exit(0);
    }
    int status;
    return waitpid(pid, &status, 0) == pid && status == 0;
}

static int run(void) {
    int server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof addr;
    if (server < 0 || bind(server, (void *)&addr, size) || listen(server, 16) ||
        getsockname(server, (void *)&addr, &size)) {
        perror("listen");
        return 1;
    }
    guint64 random[2];
    if (getrandom(random, sizeof random, 0) != sizeof random) {
        return 1;
    }
    g_autofree char *prefix =
        g_strdup_printf("/%016" G_GINT64_MODIFIER "x%016" G_GINT64_MODIFIER "x/", random[0], random[1]);
    g_autofree char *host = g_strdup_printf("127.0.0.1:%u", ntohs(addr.sin_port));
    g_autofree char *url = g_strconcat("http://", host, prefix, NULL);
    g_autofree char *exe = g_build_filename(runtime, "browser", NULL);
    viewer_url = g_strconcat(url, "?viewer", NULL);
    char *args[] = {exe, "--app", url, NULL};
    pid_t pid;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, NULL)) {
        return 1;
    }
    struct pollfd fds[] = {{server, POLLIN, 0}, {pidfd_open(pid, 0), POLLIN, 0}, {-1, POLLIN, 0}};
    while (fds[1].fd >= 0 && !stopping) {
        fds[2].fd = channel;
        if (poll(fds, 3, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (fds[1].revents) {
            int status;
            if (waitpid(pid, &status, 0) == pid && status == 0) {
                return 0;
            }
            return 1;
        }
        if (fds[2].revents) {
            live_request();
        }
        if (!fds[0].revents) {
            continue;
        }
        int fd = accept4(server, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            break;
        }
        handle(fd, host, prefix);
        close(fd);
    }
    kill(pid, SIGTERM);
    finish(pid);
    return 1;
}
int main(int argc, char **argv) {
    const char *path = g_get_home_dir();
    if (argc > 1) {
        path = argv[1];
    }
    g_autofree char *real = realpath(path, NULL);
    if (!real || !clean(real)) {
        fprintf(stderr, "Invalid project path\n");
        return 1;
    }
    if (g_file_test(real, G_FILE_TEST_IS_DIR)) {
        root = g_strdup(real);
        g_autofree char *p = g_build_filename(root, "main.tex", NULL);
        if (regular(p)) {
            set_main(p);
        }
    } else if (regular(real) && g_str_has_suffix(real, ".tex")) {
        root = g_path_get_dirname(real);
        set_main(real);
    } else {
        fprintf(stderr, "Pass a directory or .tex file\n");
        return 1;
    }
    folder = g_strdup(root);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {.sa_handler = stop};
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    if (!unpack()) {
        fprintf(stderr, "Cannot prepare the NuTeX runtime\n");
        return 1;
    }
    return run();
}
