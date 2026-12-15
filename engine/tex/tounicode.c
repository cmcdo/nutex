/* ToUnicode CMaps (tounicode.h). The rules were found by running pdfTeX on generated encodings and reading its CMaps. */
#include "tounicode.h"
#include "tex.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CODE_POINT_MAX = 0x10FFFF, CMAP_BLOCK_MAX = 100, CHAR_CODES = 256 };

static bool is_upper_hex(char c) {
    if (c >= '0' && c <= '9') {
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        return true;
    }
    return false;
}

static uint32_t hex_digit_value(char c) {
    if (c >= '0' && c <= '9') {
        return (uint32_t)(c - '0');
    }
    return (uint32_t)(c - 'A') + 10;
}

/* The next number of a value: skips spaces, then returns the text up to the next space. False at the end. */
static bool value_next_token(const char **cursor, const char **start, size_t *length) {
    const char *at = *cursor;
    while (*at == ' ') {
        at += 1;
    }
    if (*at == 0) {
        *cursor = at;
        return false;
    }
    const char *begin = at;
    while (*at != ' ' && *at != 0) {
        at += 1;
    }
    *start = begin;
    *length = (size_t)(at - begin);
    *cursor = at;
    return true;
}

/* The value of a hexadecimal number, saturating above the largest code point. */
static uint32_t token_number(const char *token, size_t length) {
    uint32_t value = 0;
    for (size_t k = 0; k < length; ++k) {
        value = value * 16 + hex_digit_value(token[k]);
        if (value > CODE_POINT_MAX) {
            value = CODE_POINT_MAX + 1;
        }
    }
    return value;
}

unsigned long glyph_value_first_number(const char *value) {
    const char *cursor = value;
    const char *token = NULL;
    size_t length = 0;
    if (!value_next_token(&cursor, &token, &length)) {
        return 0;
    }
    unsigned long number = 0;
    unsigned long limit = 0x7FFFFFFFFFFFFFFFul;
    for (size_t k = 0; k < length; ++k) {
        unsigned long digit = hex_digit_value(token[k]);
        if (number > (limit - digit) / 16) {
            return limit;
        }
        number = number * 16 + digit;
    }
    return number;
}

GlyphValueStatus glyph_value_check(const char *value) {
    const char *cursor = value;
    const char *token = NULL;
    size_t length = 0;
    size_t token_count = 0;
    const char *first = NULL;
    size_t first_length = 0;
    while (value_next_token(&cursor, &token, &length)) {
        for (size_t k = 0; k < length; ++k) {
            if (!is_upper_hex(token[k])) {
                return GLYPH_VALUE_INVALID;
            }
        }
        if (token_count == 0) {
            first = token;
            first_length = length;
        }
        token_count += 1;
    }
    if (token_count == 0) {
        return GLYPH_VALUE_INVALID;
    }
    if (token_count == 1) {
        uint32_t number = token_number(first, first_length);
        if (number > CODE_POINT_MAX) {
            return GLYPH_VALUE_OUT_OF_RANGE;
        }
    }
    return GLYPH_VALUE_OK;
}

typedef struct {
    GlyphEntry entry;
    size_t seq;
} SeqEntry;

static int seq_entry_compare(const void *a, const void *b) {
    const SeqEntry *x = a;
    const SeqEntry *y = b;
    int order = strcmp(x->entry.name, y->entry.name);
    if (order != 0) {
        return order;
    }
    if (x->seq < y->seq) {
        return -1;
    }
    if (x->seq > y->seq) {
        return 1;
    }
    return 0;
}

size_t glyph_entries_sort_unique(GlyphEntry *entries, size_t count) {
    if (count == 0) {
        return 0;
    }
    SeqEntry *tagged = xmalloc(count * sizeof *tagged);
    for (size_t k = 0; k < count; ++k) {
        tagged[k].entry = entries[k];
        tagged[k].seq = k;
    }
    qsort(tagged, count, sizeof *tagged, seq_entry_compare);
    size_t kept = 0;
    for (size_t k = 0; k < count; ++k) {
        bool last_of_name = true;
        if (k + 1 < count) {
            if (strcmp(tagged[k].entry.name, tagged[k + 1].entry.name) == 0) {
                last_of_name = false;
            }
        }
        if (last_of_name) {
            entries[kept] = tagged[k].entry;
            kept += 1;
        }
    }
    free(tagged);
    return kept;
}

static const char *table_find(const GlyphTable *table, const char *name) {
    for (const GlyphTable *level = table; level != NULL; level = level->fallback) {
        size_t low = 0;
        size_t high = level->count;
        while (low < high) {
            size_t middle = low + (high - low) / 2;
            int order = strcmp(name, level->entries[middle].name);
            if (order == 0) {
                return level->entries[middle].value;
            }
            if (order < 0) {
                high = middle;
            } else {
                low = middle + 1;
            }
        }
    }
    return NULL;
}

/* The text of a glyph: nothing, one code point, or a string of hexadecimal digits (UTF-16 code units, four to a unit). */
typedef enum { UNI_NONE, UNI_CODE, UNI_TEXT } UniKind;

typedef struct {
    UniKind kind;
    uint32_t code;
    StrBuf text;
} Unicode;

static void unicode_free(Unicode *u) {
    strbuf_free(&u->text);
    u->kind = UNI_NONE;
    u->code = 0;
}

static void text_append(StrBuf *out, const char *text) {
    strbuf_append_text(out, text);
}

static void buffer_append(StrBuf *out, const StrBuf *more) {
    for (size_t k = 0; k < more->length; ++k) {
        strbuf_append(out, more->data[k]);
    }
}

/* A code point as UTF-16 in hexadecimal: four digits, or a surrogate pair for a code point above FFFF. */
static void code_append(StrBuf *out, uint32_t code) {
    char digits[16];
    if (code >= 0x10000) {
        uint32_t offset = code - 0x10000;
        uint32_t high = 0xD800 + (offset >> 10);
        uint32_t low = 0xDC00 + (offset & 0x3FF);
        snprintf(digits, sizeof digits, "%04X%04X", (unsigned)high, (unsigned)low);
    } else {
        snprintf(digits, sizeof digits, "%04X", (unsigned)code);
    }
    text_append(out, digits);
}

/* What the table says: one number is a code point, several are a string kept as written, with the spaces taken out. */
static void value_decode(const char *value, Unicode *u) {
    const char *cursor = value;
    const char *token = NULL;
    size_t length = 0;
    size_t token_count = 0;
    while (value_next_token(&cursor, &token, &length)) {
        token_count += 1;
    }
    u->kind = UNI_NONE;
    if (token_count == 1) {
        cursor = value;
        if (value_next_token(&cursor, &token, &length)) {
            u->kind = UNI_CODE;
            u->code = token_number(token, length);
        }
        return;
    }
    u->kind = UNI_TEXT;
    cursor = value;
    while (value_next_token(&cursor, &token, &length)) {
        for (size_t k = 0; k < length; ++k) {
            strbuf_append(&u->text, (uint8_t)token[k]);
        }
    }
}

static bool surrogate(uint32_t code) {
    if (code >= 0xD800 && code <= 0xDFFF) {
        return true;
    }
    return false;
}

/* One part of a glyph name: the table first (under "tfm:<font>/<name>", which is how an entry is made specific to one TFM font,
 * and then under the name itself), then `uniXXXX...` (one or more groups of four digits) and `uXXXX` to `uXXXXXX`. */
static bool part_resolve(const char *tfm_name, const char *name, const GlyphTable *table, Unicode *u) {
    size_t key_length = strlen("tfm:") + strlen(tfm_name) + 1 + strlen(name);
    char *key = xmalloc(key_length + 1);
    snprintf(key, key_length + 1, "tfm:%s/%s", tfm_name, name);
    const char *value = table_find(table, key);
    free(key);
    if (value == NULL) {
        value = table_find(table, name);
    }
    if (value != NULL) {
        /* an entry with no value (one that \pdfglyphtounicode was given a number out of range for) stands for no text, and
         * hides the entries and the forms that would give the name some */
        if (value[0] == 0) {
            return false;
        }
        value_decode(value, u);
        return u->kind != UNI_NONE;
    }
    size_t length = strlen(name);
    if (length > 3 && strncmp(name, "uni", 3) == 0) {
        if ((length - 3) % 4 != 0) {
            return false;
        }
        for (size_t k = 3; k < length; ++k) {
            if (!is_upper_hex(name[k])) {
                return false;
            }
        }
        size_t groups = (length - 3) / 4;
        for (size_t g = 0; g < groups; ++g) {
            uint32_t unit = token_number(name + 3 + 4 * g, 4);
            if (surrogate(unit)) {
                return false;
            }
        }
        if (groups == 1) {
            u->kind = UNI_CODE;
            u->code = token_number(name + 3, 4);
            return true;
        }
        u->kind = UNI_TEXT;
        for (size_t g = 0; g < groups; ++g) {
            code_append(&u->text, token_number(name + 3 + 4 * g, 4));
        }
        return true;
    }
    if (name[0] == 'u' && length >= 5 && length <= 7) {
        for (size_t k = 1; k < length; ++k) {
            if (!is_upper_hex(name[k])) {
                return false;
            }
        }
        uint32_t code = token_number(name + 1, length - 1);
        if (code > CODE_POINT_MAX) {
            return false;
        }
        if (surrogate(code)) {
            return false;
        }
        u->kind = UNI_CODE;
        u->code = code;
        return true;
    }
    return false;
}

/* The text of a glyph name: cut at the first dot; a name with an underscore is a ligature, the text of its parts one after the
 * other (a ligature always has text, if only empty); a name without one is the text of its one part, or nothing. */
static void name_resolve(const char *tfm_name, const char *name, const GlyphTable *table, Unicode *u) {
    u->kind = UNI_NONE;
    size_t base_length = strcspn(name, ".");
    if (base_length == 0) {
        return;
    }
    char *base = xmalloc(base_length + 1);
    memcpy(base, name, base_length);
    base[base_length] = 0;
    if (strchr(base, '_') == NULL) {
        part_resolve(tfm_name, base, table, u);
        free(base);
        return;
    }
    u->kind = UNI_TEXT;
    const char *cursor = base;
    while (*cursor != 0) {
        size_t part_length = strcspn(cursor, "_");
        if (part_length > 0) {
            char *part = xmalloc(part_length + 1);
            memcpy(part, cursor, part_length);
            part[part_length] = 0;
            Unicode found;
            memset(&found, 0, sizeof found);
            if (part_resolve(tfm_name, part, table, &found)) {
                if (found.kind == UNI_CODE) {
                    code_append(&u->text, found.code);
                } else {
                    buffer_append(&u->text, &found.text);
                }
            }
            unicode_free(&found);
            free(part);
        }
        cursor += part_length;
        if (*cursor == '_') {
            cursor += 1;
        }
    }
    free(base);
}

static void put_text(StrBuf *out, const char *text) {
    strbuf_append_text(out, text);
}

typedef struct {
    unsigned first;
    unsigned count;
    uint32_t destination;
} CodeRange;

void tounicode_cmap(StrBuf *out, const char *tfm_name, const char *ordering, const char *const glyph_names[CHAR_CODES], const GlyphTable *table) {
    Unicode entries[CHAR_CODES];
    memset(entries, 0, sizeof entries);
    for (int c = 0; c < CHAR_CODES; ++c) {
        if (glyph_names[c] != NULL) {
            name_resolve(tfm_name, glyph_names[c], table, &entries[c]);
        }
    }
    CodeRange ranges[CHAR_CODES];
    unsigned singles[CHAR_CODES];
    size_t range_count = 0;
    size_t single_count = 0;
    int i = 0;
    while (i < CHAR_CODES) {
        if (entries[i].kind == UNI_NONE) {
            i += 1;
            continue;
        }
        if (entries[i].kind == UNI_TEXT) {
            singles[single_count] = (unsigned)i;
            single_count += 1;
            i += 1;
            continue;
        }
        int j = i;
        while (j + 1 < CHAR_CODES && entries[j + 1].kind == UNI_CODE && entries[j + 1].code == entries[j].code + 1) {
            j += 1;
        }
        unsigned start = (unsigned)i;
        unsigned left = (unsigned)(j - i + 1);
        while (left > 0) {
            uint32_t destination = entries[start].code;
            unsigned limit = (256 - (destination & 0xFF)) / 2 + 1;
            unsigned chunk = left;
            if (chunk > limit) {
                chunk = limit;
            }
            if (chunk == 1) {
                singles[single_count] = start;
                single_count += 1;
            } else {
                ranges[range_count].first = start;
                ranges[range_count].count = chunk;
                ranges[range_count].destination = destination;
                range_count += 1;
            }
            start += chunk;
            left -= chunk;
        }
        i = j + 1;
    }
    put_text(out, "%!PS-Adobe-3.0 Resource-CMap\n");
    put_text(out, "%%DocumentNeededResources: ProcSet (CIDInit)\n");
    put_text(out, "%%IncludeResource: ProcSet (CIDInit)\n");
    strbuf_printf(out, "%%%%BeginResource: CMap (TeX-%s-0)\n", ordering);
    strbuf_printf(out, "%%%%Title: (TeX-%s-0 TeX %s 0)\n", ordering, ordering);
    put_text(out, "%%Version: 1.000\n");
    put_text(out, "%%EndComments\n");
    put_text(out, "/CIDInit /ProcSet findresource begin\n");
    put_text(out, "12 dict begin\n");
    put_text(out, "begincmap\n");
    put_text(out, "/CIDSystemInfo\n");
    put_text(out, "<< /Registry (TeX)\n");
    strbuf_printf(out, "/Ordering (%s)\n", ordering);
    put_text(out, "/Supplement 0\n");
    put_text(out, ">> def\n");
    strbuf_printf(out, "/CMapName /TeX-%s-0 def\n", ordering);
    put_text(out, "/CMapType 2 def\n");
    put_text(out, "1 begincodespacerange\n");
    put_text(out, "<00> <FF>\n");
    put_text(out, "endcodespacerange\n");
    if (range_count == 0) {
        put_text(out, "0 beginbfrange\n");
        put_text(out, "endbfrange\n");
    }
    for (size_t block = 0; block < range_count; block += CMAP_BLOCK_MAX) {
        size_t in_block = range_count - block;
        if (in_block > CMAP_BLOCK_MAX) {
            in_block = CMAP_BLOCK_MAX;
        }
        strbuf_printf(out, "%zu beginbfrange\n", in_block);
        for (size_t k = block; k < block + in_block; ++k) {
            strbuf_printf(out, "<%02X> <%02X> <", ranges[k].first, ranges[k].first + ranges[k].count - 1);
            code_append(out, ranges[k].destination);
            put_text(out, ">\n");
        }
        put_text(out, "endbfrange\n");
    }
    if (single_count == 0) {
        put_text(out, "0 beginbfchar\n");
        put_text(out, "endbfchar\n");
    }
    for (size_t block = 0; block < single_count; block += CMAP_BLOCK_MAX) {
        size_t in_block = single_count - block;
        if (in_block > CMAP_BLOCK_MAX) {
            in_block = CMAP_BLOCK_MAX;
        }
        strbuf_printf(out, "%zu beginbfchar\n", in_block);
        for (size_t k = block; k < block + in_block; ++k) {
            unsigned code = singles[k];
            strbuf_printf(out, "<%02X> <", code);
            if (entries[code].kind == UNI_CODE) {
                code_append(out, entries[code].code);
            } else {
                buffer_append(out, &entries[code].text);
            }
            put_text(out, ">\n");
        }
        put_text(out, "endbfchar\n");
    }
    put_text(out, "endcmap\n");
    put_text(out, "CMapName currentdict /CMap defineresource pop\n");
    put_text(out, "end\n");
    put_text(out, "end\n");
    put_text(out, "%%EndResource\n");
    put_text(out, "%%EOF\n");
    for (int c = 0; c < CHAR_CODES; ++c) {
        unicode_free(&entries[c]);
    }
}
