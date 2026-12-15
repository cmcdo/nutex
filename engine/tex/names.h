/* Control-sequence name table (roadmap 4.2). Append-only for the life of the process:
 * an id existing is not semantic state, its meaning is a MEANING cell. */
#ifndef NUTEX_TEX_NAMES_H
#define NUTEX_TEX_NAMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t NameId;

/* Fixed id layout: 256 active characters, 256 single-character control symbols, the
 * null control sequence (\csname\endcsname), then interned multi-character names.
 * In a Unicode document (`utf8`, docs/tex-core-roadmap.md 5.92) a name is the UTF-8 encoding of its characters; a single character from
 * 256 on is the interned name of its encoding, and an active character from 256 on the interned name of NAME_ACTIVE_PREFIX and its
 * encoding (a byte that no UTF-8 text holds). */
enum { NAME_ACTIVE_BASE = 0, NAME_SINGLE_BASE = 256, NAME_NULL = 512, NAME_FIRST_MULTI = 513 };
#define NAME_NONE ((NameId)0xFFFFFFFFu)

typedef struct {
    uint8_t *pool;
    size_t pool_len, pool_cap;
    uint32_t *start, *length;           /* per multi-character id, indexed by id - NAME_FIRST_MULTI */
    size_t count, count_cap;
    NameId *table;                      /* open addressing; NAME_NONE marks an empty slot */
    size_t table_cap;
    bool utf8;                          /* a Unicode document: fixed for the life of the table */
} Names;
#define NAME_ACTIVE_PREFIX 0xFFu

void names_init(Names *names);
void names_free(Names *names);
/* Length 0 gives NAME_NULL and length 1 a single-character id; both always exist. */
NameId name_lookup(Names *names, const uint8_t *text, size_t length);
/* Like name_lookup but never creates: NAME_NONE if absent. */
/* An id that name_lookup can never return: for control sequences that no input can spell, such
 * as TeX's frozen \relax. */
NameId name_add_hidden(Names *names, const uint8_t *text, size_t length);
NameId name_find(const Names *names, const uint8_t *text, size_t length);
const uint8_t *name_text(const Names *names, NameId id, size_t *length);
size_t name_count(const Names *names);   /* ids in use: NAME_FIRST_MULTI + multi-character names */

/* The parts of the four functions below for a code from 256 on, or an interned name: only a Unicode document has those (names.c). */
NameId name_active_wide(Names *names, uint32_t c);
NameId name_single_wide(Names *names, uint32_t c);
long name_active_char_wide(const Names *names, NameId id);
long name_single_char_wide(const Names *names, NameId id);

/* The id of the active character c, and of the control symbol or one-letter control word of c (any code in a Unicode document, below
 * 256 otherwise); may intern a name. Inline, so that an 8-bit document pays one comparison. */
static inline NameId name_active(Names *names, uint32_t c) {
    if (c < 256) {
        return NAME_ACTIVE_BASE + c;
    }
    return name_active_wide(names, c);
}

static inline NameId name_single(Names *names, uint32_t c) {
    if (c < 256) {
        return NAME_SINGLE_BASE + c;
    }
    return name_single_wide(names, c);
}

/* The character an id stands for as an active character, or as a single-character control sequence; -1 when it is not one. */
static inline long name_active_char(const Names *names, NameId id) {
    if (id < NAME_SINGLE_BASE) {
        return (long)(id - NAME_ACTIVE_BASE);
    }
    if (!names->utf8) {
        return -1;
    }
    return name_active_char_wide(names, id);
}

static inline long name_single_char(const Names *names, NameId id) {
    if (id >= NAME_SINGLE_BASE && id < NAME_NULL) {
        return (long)(id - NAME_SINGLE_BASE);
    }
    if (!names->utf8) {
        return -1;
    }
    return name_single_char_wide(names, id);
}

#endif
