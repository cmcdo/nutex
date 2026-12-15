#include "toks.h"

#include <stdlib.h>
#include "xalloc.h"
#include <string.h>

static uint32_t hash_tokens(const Token *tokens, size_t length) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < length; ++i) {
        h = (h ^ tokens[i]) * 0x9E3779B1u;
        h ^= h >> 15;
    }
    return h;
}

TokList *toklist_alloc(size_t length) {
    TokList *list = xmalloc(sizeof *list + length * sizeof(Token));
    list->refs = 1;
    list->length = (uint32_t)length;
    list->hash = 0;
    list->hashed = false;
    list->marks = MARKS_UNKNOWN;
    list->kind = TOKLIST_TOKENS;
    return list;
}

bool toklist_has_marks(TokList *list) {
    if (list->marks == MARKS_UNKNOWN) {
        list->marks = MARKS_NONE;
        for (uint32_t i = 0; i < list->length; ++i) {
            if (TOK_IS_LINE_MARK(list->tokens[i])) {
                list->marks = MARKS_SOME;
                break;
            }
        }
    }
    return list->marks == MARKS_SOME;
}

TokList *toklist_new(const Token *tokens, size_t length) {
    TokList *list = toklist_alloc(length);
    if (length > 0) {
        memcpy(list->tokens, tokens, length * sizeof(Token));
    }
    return list;
}

uint32_t toklist_hash(TokList *list) {
    if (!list->hashed) {
        list->hash = hash_tokens(list->tokens, list->length);
        list->hashed = true;
    }
    return list->hash;
}

bool toklist_equal(TokList *a, TokList *b) {
    if (a == b) return true;
    if (a->kind != b->kind) return false;
    if (a->length != b->length || toklist_hash(a) != toklist_hash(b)) return false;
    return !memcmp(a->tokens, b->tokens, a->length * sizeof(Token));
}

void tokbuf_grow(TokBuf *buffer) {
    buffer->capacity = buffer->capacity ? buffer->capacity * 2 : 16;
    buffer->data = xrealloc(buffer->data, buffer->capacity * sizeof(Token));
}

void tokbuf_free(TokBuf *buffer) {
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = buffer->capacity = 0;
}

TokList *toklist_from_buf(const TokBuf *buffer) { return toklist_new(buffer->data, buffer->length); }
