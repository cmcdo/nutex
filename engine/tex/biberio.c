/* The file system as NuTeX's Biber sees it, every answer recorded (biberio.h). */
#define _POSIX_C_SOURCE 200809L
#include "biberio.h"
#include "buffers.h"
#include "stage.h"
#include "tex.h"
#include "xalloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void questions_clear(BioRecord *record) {
    for (size_t i = 0; i < record->count; ++i) {
        free(record->items[i].name);
        free(record->items[i].path);
        free(record->items[i].data);
    }
    free(record->items);
    record->items = NULL;
    record->count = 0;
    record->capacity = 0;
}

void bio_clear(BioRecord *record) {
    questions_clear(record);
    record->fetch_error[0] = 0;
}

void bio_free(BioRecord *record) {
    if (record == NULL) {
        return;
    }
    questions_clear(record);
}

void bio_trees_free(BioTrees *trees) {
    if (trees == NULL) {
        return;
    }
    tree_free(trees->bib_tree);
    tree_free(trees->tex_tree);
    trees->bib_tree = NULL;
    trees->tex_tree = NULL;
}

static BioQuestion *add_question(BioRecord *r, BioKind kind, const char *name) {
    r->items = xgrow(r->items, &r->capacity, r->count + 1, sizeof *r->items, 16);
    BioQuestion *q = &r->items[r->count];
    r->count += 1;
    memset(q, 0, sizeof *q);
    q->kind = kind;
    q->name = xstrdup(name);
    return q;
}

/* A file the client buffered (buffers.c), else the file as the build in progress sees it (stage.h): one its passes wrote, or the
 * disk's. */
static bool read_bytes(const char *path, uint8_t **data, size_t *length) {
    uint64_t version = 0;
    if (buffer_copy(path, data, length, &version)) {
        return true;
    }
    return stage_read(path, data, length);
}

static bool answer_exists(const char *path) {
    uint8_t *data = NULL;
    size_t length = 0;
    uint64_t version = 0;
    if (buffer_copy(path, &data, &length, &version)) {
        free(data);
        return true;
    }
    StageView staged;
    StageState state = stage_find(path, &staged);
    switch (state) {
    case STAGE_NONE:
        break;
    case STAGE_PRESENT:
        return true;
    case STAGE_REMOVED:
        return false;
    case STAGE_DIR:
        return true;                /* (as stat finds a directory on disk) */
    }
    struct stat st;
    return stat(path, &st) == 0;
}

static bool answer_nonempty(const char *path) {
    uint8_t *data = NULL;
    size_t length = 0;
    uint64_t version = 0;
    if (buffer_copy(path, &data, &length, &version)) {
        free(data);
        return length > 0;
    }
    StageView staged;
    StageState state = stage_find(path, &staged);
    switch (state) {
    case STAGE_NONE:
        break;
    case STAGE_PRESENT:
        return staged.length > 0;
    case STAGE_REMOVED:
        return false;
    case STAGE_DIR:
        return true;                /* (as stat gives a directory on disk a size) */
    }
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

static bool ends_with(const char *text, const char *suffix) {
    size_t n = strlen(text);
    size_t m = strlen(suffix);
    return m <= n && memcmp(text + n - m, suffix, m) == 0;
}

/* The tree's answer for a name: a path (malloc'd) or NULL. */
static char *answer_kpsewhich(BioRecord *r, const char *name) {
    if (name[0] == 0 || strchr(name, '/') != NULL) {
        /* kpsewhich of a name with a directory looks only there; Biber looked already */
        return NULL;
    }
    char *path = NULL;
    char why[1024];
    TreeResult result = TREE_ABSENT;
    if (ends_with(name, ".bib")) {
        result = tree_get(&r->trees->bib_tree, "bibtex/bib", name, &path, why, sizeof why);
    } else {
        result = tree_get(&r->trees->tex_tree, "tex", name, &path, why, sizeof why);
    }
    if (result == TREE_FAILED && r->fetch_error[0] == 0) {
        snprintf(r->fetch_error, sizeof r->fetch_error, "%s", why);
    }
    if (result != TREE_FOUND) {
        free(path);
        return NULL;
    }
    return path;
}

/* The callbacks of the NbIo (nutex_biber.h): the context is the record. */
static bool io_exists(void *context, const char *path) {
    BioQuestion *q = add_question(context, BIO_EXISTS, path);
    q->found = answer_exists(path);
    return q->found;
}

static bool io_nonempty(void *context, const char *path) {
    BioQuestion *q = add_question(context, BIO_SIZE, path);
    q->found = answer_nonempty(path);
    return q->found;
}

static bool io_read(void *context, const char *path, const uint8_t **data, size_t *length) {
    BioQuestion *q = add_question(context, BIO_READ, path);
    uint8_t *bytes = NULL;
    size_t n = 0;
    q->found = read_bytes(path, &bytes, &n);
    if (!q->found) {
        return false;
    }
    q->data = bytes;
    q->length = n;
    *data = bytes;
    *length = n;
    return true;
}

static const char *io_kpsewhich(void *context, const char *name) {
    BioRecord *r = context;
    char *path = answer_kpsewhich(r, name);
    BioQuestion *q = add_question(r, BIO_KPSEWHICH, name);
    q->found = path != NULL;
    q->path = path;
    return path;
}

void bio_io(BioRecord *record, NbIo *io) {
    io->context = record;
    io->exists = io_exists;
    io->nonempty = io_nonempty;
    io->read = io_read;
    io->kpsewhich = io_kpsewhich;
}

bool bio_unchanged(BioRecord *record) {
    for (size_t i = 0; i < record->count; ++i) {
        const BioQuestion *q = &record->items[i];
        switch (q->kind) {
        case BIO_EXISTS:
            if (answer_exists(q->name) != q->found) {
                return false;
            }
            break;
        case BIO_SIZE:
            if (answer_nonempty(q->name) != q->found) {
                return false;
            }
            break;
        case BIO_READ: {
            uint8_t *bytes = NULL;
            size_t n = 0;
            bool found = read_bytes(q->name, &bytes, &n);
            bool same = found == q->found;
            if (same && found) {
                same = n == q->length && (n == 0 || memcmp(bytes, q->data, n) == 0);
            }
            free(bytes);
            if (!same) {
                return false;
            }
            break;
        }
        case BIO_KPSEWHICH: {
            char *path = answer_kpsewhich(record, q->name);
            bool same = (path != NULL) == q->found;
            if (same && path != NULL) {
                same = strcmp(path, q->path) == 0;
            }
            free(path);
            if (!same) {
                return false;
            }
            break;
        }
        }
    }
    return true;
}
