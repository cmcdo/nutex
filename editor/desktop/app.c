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
    FILE *in, *out;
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

static void shutdown_compiler(void) {
    if (!compiler.pid) {
        return;
    }
    if (compiler.in) {
        fputs("quit\n", compiler.in);
        fclose(compiler.in);
    }
    if (compiler.out) {
        fclose(compiler.out);
    }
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

static bool launch(const char *dir) {
    g_autofree char *exe = g_build_filename(runtime, "nutex", NULL);
    g_autofree char *name = g_strconcat("./", strrchr(document, '/') + 1, NULL);
    char *args[] = {exe, "serve", "--no-session", "--build-timeout", "60000", name, NULL};
    int in, out;
    if (!g_spawn_async_with_pipes(dir, args, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_CLOEXEC_PIPES,
                                  NULL, NULL, &compiler.pid, &in, &out, NULL, NULL)) {
        return false;
    }
    compiler.epoch++;
    compiler.fonts = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    compiler.in = fdopen(in, "w");
    compiler.out = fdopen(out, "r");
    if (!compiler.in || !compiler.out) {
        if (!compiler.in) {
            close(in);
        }
        if (!compiler.out) {
            close(out);
        }
        shutdown_compiler();
        return false;
    }
    return true;
}
struct View {
    unsigned first, last;
    bool glyph[32], keep, success;
};
static bool reply(const char *prefix, struct View *v) {
    if (fflush(compiler.in)) {
        return false;
    }
    char line[8192];
    while (!stopping && fgets(line, sizeof line, compiler.out)) {
        if (!strchr(line, '\n') || g_str_has_prefix(line, "error ")) {
            return false;
        }
        if (g_str_has_prefix(line, prefix)) {
            v->success = g_str_has_prefix(line, "build status=0 committed=1");
            return true;
        }
        unsigned id;
        bool glyph = g_str_has_prefix(line, "glyphs n=");
        char key[33];
        if (sscanf(line, "font id=%9u key=%32[0-9a-f]", &id, key) == 2) {
            g_hash_table_replace(compiler.fonts, GUINT_TO_POINTER(id), g_strdup(key));
        } else if (sscanf(line, "glyphs n=%9u", &id) == 1 || sscanf(line, "page n=%9u", &id) == 1) {
            if (v->first && id >= v->first && id <= v->last) {
                v->glyph[id - v->first] = glyph;
            }
        } else if (g_str_has_prefix(line, "pages keep=")) {
            v->keep = g_str_has_prefix(line, "pages keep=1");
        }
    }
    return false;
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
    if (v->first &&
        (fprintf(in, "view %u %u glyphs\n", v->first, v->last) < 0 || !reply("view first=", v))) {
        return false;
    }
    return fputs("build\n", in) >= 0 && reply("build status=", v);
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
    g_string_printf(sizes, "Built in %.1f ms\n", (g_get_monotonic_time() - start) / 1000.0);
    if (!render(sizes, "sizes", NULL)) {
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

static const char *action(char *op, const char *data, GString *out, const char **mime) {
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
        if (sscanf(query, "first=%7u&last=%7u", &v.first, &v.last) != 2 || !v.first ||
            v.last > 65535 || v.last < v.first || v.last - v.first >= 32) {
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
    if (!*op) {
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
    bool valid = false, have_length = false;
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
            if (!g_str_has_prefix(value, "http://") || !eq(value + 7, host)) {
                return;
            }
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
                "no-referrer\r\nContent-Security-Policy: default-src 'self'; script-src "
                "'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'\r\n\r\n",
                status, mime, out->len) < 0) {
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
    char *args[] = {exe, "--app", url, NULL};
    pid_t pid;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, NULL)) {
        return 1;
    }
    struct pollfd fds[] = {{server, POLLIN, 0}, {pidfd_open(pid, 0), POLLIN, 0}};
    while (fds[1].fd >= 0 && !stopping) {
        if (poll(fds, 2, -1) < 0) {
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
