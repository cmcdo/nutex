/* Tokens and immutable token lists (roadmap 4.2). */
#ifndef NUTEX_TEX_TOKS_H
#define NUTEX_TEX_TOKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "names.h"

/* A token is 32 bits. Character tokens are (category << 8) | code with category 1..15
 * (never 0 escape; a space is category 10). Control-sequence tokens are TOK_CS_FLAG | id.
 * A character code has 21 bits (Unicode documents, docs/tex-core-roadmap.md 5.92): bits 0..7 of the code are bits 0..7 of the token and
 * bits 8..20 are bits 12..24, so that a code below 256 (every code of an 8-bit document) gives the token it always gave. */
typedef uint32_t Token;
#define TOK_CS_FLAG 0x10000000u
#define TOK_IS_CS(t) (((t) & TOK_CS_FLAG) != 0)
#define TOK_CS(id) (TOK_CS_FLAG | (id))
#define TOK_CS_ID(t) ((t) & ~TOK_CS_FLAG)
#define TOK_CHAR(cat, chr) ((Token)(((Token)(cat) << 8) | ((Token)(chr) & 0xFFu) | (((Token)(chr) & 0x1FFF00u) << 4)))
#define TOK_CAT(t) (((t) >> 8) & 0xF)
#define TOK_CODE(t) (((t) & 0xFFu) | (((t) >> 4) & 0x1FFF00u))
/* The argument of a special token (category 0): a parameter number or the code of a match character. */
#define TOK_SPEC_CODE(t) ((t) & 0xFFu)
/* Every token below TOK_NARROW_LIMIT is a character token whose code is below 256: its category is t >> 8 (a special token has a kind of
 * 1 or more in bits 16..19, a control sequence TOK_CS_FLAG, a wider code bits 12..24). The hot paths of an 8-bit document test this
 * instead of the category and decode such a token with TOK_NARROW_CODE (mouth.c, get_next). */
#define TOK_NARROW_LIMIT 0x1000u
#define TOK_NARROW_CODE(t) ((t) & 0xFFu)

/* Special tokens (category 0, which no source character can have): macro parameter text,
 * body parameters, and markers. The kind is in bits 16..19, an argument in the low byte. */
enum { SPEC_MATCH = 1, SPEC_END_MATCH, SPEC_OUT_PARAM, SPEC_DONT_EXPAND, SPEC_PROTECTED, SPEC_LINE, SPEC_ORIGINAL };
#define TOK_SPECIAL(kind, code) ((Token)(((kind) << 16) | ((code) & 0xFF)))
#define TOK_SPECIAL_KIND(t) (((t) >> 16) & 0xF)

/* A line mark (docs/tex-core-roadmap.md 5.27): the line number of a root-file line that `\the` put into an expanding text, kept
 * as the line's id until something reads, prints or compares the list (record.c turns it into digits then). Category 0, kind
 * SPEC_LINE; the id has 20 bits, in bits 0..7, 12..15 and 20..27 (bits 8..11 are the category and 16..19 the kind). */
enum { LINE_MARK_ID_MAX = (1 << 20) - 1 };
#define TOK_LINE_MARK(id) ((Token)(((Token)SPEC_LINE << 16) | ((Token)(id) & 0xFFu) | ((((Token)(id) >> 8) & 0xFu) << 12) | \
                                    ((((Token)(id) >> 12) & 0xFFu) << 20)))
#define TOK_IS_LINE_MARK(t) (((t) & (TOK_CS_FLAG | 0xF0F00u)) == ((Token)SPEC_LINE << 16))
#define TOK_LINE_MARK_ID(t) ((uint32_t)(((t) & 0xFFu) | ((((t) >> 12) & 0xFu) << 8) | ((((t) >> 20) & 0xFFu) << 12)))

/* A transient original-meaning token. Like a line mark, its payload has 20
 * bits. Expanded-text scanning materializes it as a primitive-prefix/name
 * pair, so this representation never escapes into a document macro body. */
#define TOK_ORIGINAL(id) ((TOK_LINE_MARK(id) & ~0xF0000u) | ((Token)SPEC_ORIGINAL << 16))
#define TOK_IS_ORIGINAL(t) (((t) & (TOK_CS_FLAG | 0xF0F00u)) == ((Token)SPEC_ORIGINAL << 16))
#define TOK_ORIGINAL_ID(t) TOK_LINE_MARK_ID(t)

/* Whether a list holds line marks: not known yet, none, some (toklist_has_marks). */
enum { MARKS_UNKNOWN, MARKS_NONE, MARKS_SOME };

/* What a list holds: tokens, or raw values (numbers and dimensions: the shape and penalty arrays of \parshape and e-TeX's
 * \interlinepenalties and its relatives, the page insertion records), which are not tokens and are never read as tokens. Lists
 * of the two kinds are never equal, so the table never gives one entry to both (docs/tex-core-roadmap.md 5.52). */
enum { TOKLIST_TOKENS, TOKLIST_VALUES };

/* Immutable, reference counted, with a content hash computed the first time it is asked for (toklist_hash): most lists are
 * read once and dropped (\the, \string, \number, a backed-up keyword) and are never interned or compared. Equality is hash
 * reject, then a full compare: a hash alone never decides. */
typedef struct TokList {
    uint32_t refs, length, hash;
    bool hashed;                /* `hash` holds the hash of the tokens */
    uint8_t marks;              /* MARKS_*: whether the tokens hold a line mark, found the first time it is asked for */
    uint8_t kind;               /* TOKLIST_*: set by whoever makes the list, before anyone else sees it */
    Token tokens[];
} TokList;

TokList *toklist_new(const Token *tokens, size_t length);   /* refs = 1 */
/* A list of `length` tokens that the caller fills in before anyone else sees it (refs = 1). */
TokList *toklist_alloc(size_t length);
static inline TokList *toklist_retain(TokList *list) {
    list->refs += 1;
    return list;
}
/* inline: every token level that ends releases its list */
static inline void toklist_release(TokList *list) {
    if (list == NULL) {
        return;
    }
    list->refs -= 1;
    if (list->refs == 0) {
        free(list);
    }
}
uint32_t toklist_hash(TokList *list);
bool toklist_equal(TokList *a, TokList *b);
/* Whether the list holds a line mark (found the first time, then kept in `marks`). */
bool toklist_has_marks(TokList *list);

/* Growable buffer used while a list is being built. */
typedef struct { Token *data; size_t length, capacity; } TokBuf;
void tokbuf_grow(TokBuf *buffer);
/* inline: a push is the inner loop of scanning macro arguments and token lists */
static inline void tokbuf_push(TokBuf *buffer, Token token) {
    if (buffer->length == buffer->capacity) {
        tokbuf_grow(buffer);
    }
    buffer->data[buffer->length] = token;
    buffer->length += 1;
}
void tokbuf_free(TokBuf *buffer);
TokList *toklist_from_buf(const TokBuf *buffer);

#endif
