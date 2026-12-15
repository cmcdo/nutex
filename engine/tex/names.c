#include "names.h"

#include <stdlib.h>
#include "util.h"
#include "xalloc.h"
#include "utf8.h"
#include <string.h>

static uint8_t byte_values[256];
static uint8_t latin_utf8[128][2];      /* the UTF-8 encodings of 128..255: the names of their control symbols in a Unicode document */
static const uint8_t empty_text[1] = {0};

void names_init(Names *names) {
    memset(names, 0, sizeof *names);
    for (int i = 0; i < 256; ++i) byte_values[i] = (uint8_t)i;
    for (int i = 0; i < 128; ++i) {
        uint8_t out[4];
        utf8_encode((uint32_t)(128 + i), out);
        latin_utf8[i][0] = out[0];
        latin_utf8[i][1] = out[1];
    }
    names->table_cap = 256;
    names->table = xmalloc(names->table_cap * sizeof *names->table);
    for (size_t i = 0; i < names->table_cap; ++i) names->table[i] = NAME_NONE;
}

void names_free(Names *names) {
    free(names->pool); free(names->start); free(names->length); free(names->table);
    memset(names, 0, sizeof *names);
}

size_t name_count(const Names *names) { return NAME_FIRST_MULTI + names->count; }

const uint8_t *name_text(const Names *names, NameId id, size_t *length) {
    if (id < 256) { *length = 1; return &byte_values[id]; }
    if (id < NAME_NULL) {
        uint32_t c = id - NAME_SINGLE_BASE;
        if (names->utf8 && c >= 128) {
            *length = 2;
            return latin_utf8[c - 128];
        }
        *length = 1;
        return &byte_values[c];
    }
    if (id == NAME_NULL) { *length = 0; return empty_text; }
    size_t index = id - NAME_FIRST_MULTI;
    *length = names->length[index];
    return names->pool + names->start[index];
}

static NameId probe(const Names *names, const uint8_t *text, size_t length, size_t *slot_out) {
    size_t mask = names->table_cap - 1, slot = fnv1a32(FNV1A32_START, text, length) & mask;
    for (;; slot = (slot + 1) & mask) {
        NameId id = names->table[slot];
        if (id == NAME_NONE) { *slot_out = slot; return NAME_NONE; }
        size_t index = id - NAME_FIRST_MULTI;
        if (names->length[index] == length && !memcmp(names->pool + names->start[index], text, length)) {
            *slot_out = slot; return id;
        }
    }
}

/* A Unicode document: the code of a name that is one character, or -1. */
static long one_char(const Names *names, const uint8_t *text, size_t length) {
    if (!names->utf8 || length < 2 || length > 4) {
        return -1;
    }
    int n = 0;
    int bad = 0;
    uint32_t c = utf8_decode(text, length, &n, &bad);
    if (bad || (size_t)n != length) {
        return -1;
    }
    return (long)c;
}

NameId name_find(const Names *names, const uint8_t *text, size_t length) {
    if (length == 0) return NAME_NULL;
    if (length == 1) return NAME_SINGLE_BASE + text[0];
    if (names->utf8) {
        long c = one_char(names, text, length);
        if (c >= 0 && c < 256) {
            return NAME_SINGLE_BASE + (NameId)c;
        }
    }
    size_t slot;
    return probe(names, text, length, &slot);
}

static void grow_table(Names *names) {
    size_t old_cap = names->table_cap;
    NameId *old = names->table;
    names->table_cap = old_cap * 2;
    names->table = xmalloc(names->table_cap * sizeof *names->table);
    for (size_t i = 0; i < names->table_cap; ++i) names->table[i] = NAME_NONE;
    for (size_t i = 0; i < old_cap; ++i) {
        if (old[i] == NAME_NONE) continue;
        size_t index = old[i] - NAME_FIRST_MULTI, slot;
        probe(names, names->pool + names->start[index], names->length[index], &slot);
        names->table[slot] = old[i];
    }
    free(old);
}

NameId name_add_hidden(Names *names, const uint8_t *text, size_t length) {
    if (names->count == names->count_cap) {
        names->count_cap = names->count_cap ? names->count_cap * 2 : 256;
        names->start = xrealloc(names->start, names->count_cap * sizeof *names->start);
        names->length = xrealloc(names->length, names->count_cap * sizeof *names->length);
    }
    if (names->pool_len + length > names->pool_cap) {
        names->pool_cap = (names->pool_len + length) * 2 + 1024;
        names->pool = xrealloc(names->pool, names->pool_cap);
    }
    NameId id = (NameId)(NAME_FIRST_MULTI + names->count);
    names->start[names->count] = (uint32_t)names->pool_len;
    names->length[names->count] = (uint32_t)length;
    memcpy(names->pool + names->pool_len, text, length);
    names->pool_len += length;
    ++names->count;
    return id;
}

NameId name_lookup(Names *names, const uint8_t *text, size_t length) {
    if (length == 0) return NAME_NULL;
    if (length == 1) return NAME_SINGLE_BASE + text[0];
    if (names->utf8) {
        long c = one_char(names, text, length);
        if (c >= 0 && c < 256) {
            return NAME_SINGLE_BASE + (NameId)c;
        }
    }
    size_t slot;
    NameId found = probe(names, text, length, &slot);
    if (found != NAME_NONE) return found;
    if ((names->count + 1) * 2 > names->table_cap) { grow_table(names); probe(names, text, length, &slot); }
    if (names->count == names->count_cap) {
        names->count_cap = names->count_cap ? names->count_cap * 2 : 256;
        names->start = xrealloc(names->start, names->count_cap * sizeof *names->start);
        names->length = xrealloc(names->length, names->count_cap * sizeof *names->length);
    }
    if (names->pool_len + length > names->pool_cap) {
        names->pool_cap = (names->pool_len + length) * 2 + 1024;
        names->pool = xrealloc(names->pool, names->pool_cap);
    }
    NameId id = (NameId)(NAME_FIRST_MULTI + names->count);
    names->start[names->count] = (uint32_t)names->pool_len;
    names->length[names->count] = (uint32_t)length;
    memcpy(names->pool + names->pool_len, text, length);
    names->pool_len += length;
    ++names->count;
    names->table[slot] = id;
    return id;
}

NameId name_active_wide(Names *names, uint32_t c) {
    uint8_t text[5];
    text[0] = NAME_ACTIVE_PREFIX;
    int n = utf8_encode(c, text + 1);
    return name_lookup(names, text, (size_t)n + 1);
}

NameId name_single_wide(Names *names, uint32_t c) {
    uint8_t text[4];
    int n = utf8_encode(c, text);
    return name_lookup(names, text, (size_t)n);
}

long name_active_char_wide(const Names *names, NameId id) {
    if (id < NAME_FIRST_MULTI || id == NAME_NONE) {
        return -1;
    }
    size_t index = id - NAME_FIRST_MULTI;
    if (index >= names->count) {
        return -1;
    }
    const uint8_t *text = names->pool + names->start[index];
    size_t length = names->length[index];
    if (length < 2 || text[0] != NAME_ACTIVE_PREFIX) {
        return -1;
    }
    return one_char(names, text + 1, length - 1);
}

long name_single_char_wide(const Names *names, NameId id) {
    if (id < NAME_FIRST_MULTI || id == NAME_NONE) {
        return -1;
    }
    size_t index = id - NAME_FIRST_MULTI;
    if (index >= names->count) {
        return -1;
    }
    return one_char(names, names->pool + names->start[index], names->length[index]);
}
