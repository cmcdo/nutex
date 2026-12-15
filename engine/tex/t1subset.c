/* Subsets of Type 1 font programs (t1subset.h).
 *
 * The data flow:
 *   1. t1_split cuts the .pfb into its clear-text part and its eexec part (the binary segments, together).
 *   2. walk_clear copies the clear-text part line by line. A line is copied with its white space squeezed and trimmed and
 *      empty lines dropped (pdfTeX reads and writes lines the same way); /UniqueID goes, /FontName gets the subset tag,
 *      /FontMatrix is rewritten for SlantFont and ExtendFont, and the /Encoding array names only the glyphs used (.notdef at 0
 *      when none of them is in it).
 *   3. The eexec part is decrypted and walked the same way. The /Subrs array and the /CharStrings dictionary are not
 *      copied but read into tables of entries (their binary data stays encrypted with the charstring key, and is kept as it
 *      is); every other line is copied.
 *   4. The glyphs asked for, .notdef, and the first four subroutines are marked; a marked charstring is read (decrypted
 *      and followed operator by operator) and marks the subroutines it calls and the two glyphs of a `seac`.
 *   5. The private part is written again: the marked charstrings in the order of the file, the subroutines up to the last
 *      marked one with a one-byte `return` in place of the unmarked ones, the counts corrected; then it is encrypted. */
#include "t1subset.h"
#include "tex.h"
#include "xalloc.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    T1_ENTRIES_MAX = 65536,         /* subroutines and glyphs a font may hold */
    T1_NAME_MAX = 128,
    T1_TOKEN_MAX = 8,
    T1_TAIL_MAX = 24,
    T1_SUFFIX_MAX = 48,
    CS_STACK_MAX = 64,
    CS_DEPTH_MAX = 48
};

/* ---- byte buffers ---- */

static bool fail(char *error, size_t error_cap, const char *file_name, const char *format, ...) __attribute__((format(printf, 4, 5)));
static bool fail(char *error, size_t error_cap, const char *file_name, const char *format, ...) {
    char what[T1_ERROR_MAX];
    va_list ap;
    va_start(ap, format);
    vsnprintf(what, sizeof what, format, ap);
    va_end(ap);
    snprintf(error, error_cap, "font file %s: %s", file_name, what);
    return false;
}

/* ---- encryption (Adobe Type 1 Font Format, chapter 7) ---- */

enum { KEY_EEXEC = 55665, KEY_CHARSTRING = 4330, CRYPT_C1 = 52845, CRYPT_C2 = 22719 };

static void decrypt_bytes(const uint8_t *cipher, size_t length, uint16_t key, uint8_t *plain) {
    uint16_t r = key;
    for (size_t i = 0; i < length; ++i) {
        uint8_t c = cipher[i];
        plain[i] = (uint8_t)(c ^ (r >> 8));
        r = (uint16_t)(((uint32_t)c + (uint32_t)r) * (uint32_t)CRYPT_C1 + (uint32_t)CRYPT_C2);
    }
}

static void encrypt_bytes(const uint8_t *plain, size_t length, uint16_t key, uint8_t *cipher) {
    uint16_t r = key;
    for (size_t i = 0; i < length; ++i) {
        uint8_t c = (uint8_t)(plain[i] ^ (r >> 8));
        cipher[i] = c;
        r = (uint16_t)(((uint32_t)c + (uint32_t)r) * (uint32_t)CRYPT_C1 + (uint32_t)CRYPT_C2);
    }
}

/* ---- the standard encoding (the names `seac` and a font with /Encoding StandardEncoding mean) ---- */

static const char *standard_names[256];

static void standard_names_fill(void) {
    static bool filled = false;
    if (filled) {
        return;
    }
    static const char *const ascii[95] = {
        "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand", "quoteright", "parenleft", "parenright",
        "asterisk", "plus", "comma", "hyphen", "period", "slash", "zero", "one", "two", "three", "four", "five", "six", "seven",
        "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at", "A", "B", "C", "D", "E", "F", "G",
        "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft",
        "backslash", "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j",
        "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright",
        "asciitilde"
    };
    for (int i = 0; i < 95; ++i) {
        standard_names[32 + i] = ascii[i];
    }
    standard_names[161] = "exclamdown";
    standard_names[162] = "cent";
    standard_names[163] = "sterling";
    standard_names[164] = "fraction";
    standard_names[165] = "yen";
    standard_names[166] = "florin";
    standard_names[167] = "section";
    standard_names[168] = "currency";
    standard_names[169] = "quotesingle";
    standard_names[170] = "quotedblleft";
    standard_names[171] = "guillemotleft";
    standard_names[172] = "guilsinglleft";
    standard_names[173] = "guilsinglright";
    standard_names[174] = "fi";
    standard_names[175] = "fl";
    standard_names[177] = "endash";
    standard_names[178] = "dagger";
    standard_names[179] = "daggerdbl";
    standard_names[180] = "periodcentered";
    standard_names[182] = "paragraph";
    standard_names[183] = "bullet";
    standard_names[184] = "quotesinglbase";
    standard_names[185] = "quotedblbase";
    standard_names[186] = "quotedblright";
    standard_names[187] = "guillemotright";
    standard_names[188] = "ellipsis";
    standard_names[189] = "perthousand";
    standard_names[191] = "questiondown";
    standard_names[193] = "grave";
    standard_names[194] = "acute";
    standard_names[195] = "circumflex";
    standard_names[196] = "tilde";
    standard_names[197] = "macron";
    standard_names[198] = "breve";
    standard_names[199] = "dotaccent";
    standard_names[200] = "dieresis";
    standard_names[202] = "ring";
    standard_names[203] = "cedilla";
    standard_names[205] = "hungarumlaut";
    standard_names[206] = "ogonek";
    standard_names[207] = "caron";
    standard_names[208] = "emdash";
    standard_names[225] = "AE";
    standard_names[227] = "ordfeminine";
    standard_names[232] = "Lslash";
    standard_names[233] = "Oslash";
    standard_names[234] = "OE";
    standard_names[235] = "ordmasculine";
    standard_names[241] = "ae";
    standard_names[245] = "dotlessi";
    standard_names[248] = "lslash";
    standard_names[249] = "oslash";
    standard_names[250] = "oe";
    standard_names[251] = "germandbls";
    filled = true;
}

/* ---- the subset tag ---- */

void t1_subset_tag(const char *const *glyphs, size_t glyph_count, const char *ps_name, int attempt, char tag[T1_TAG_LENGTH + 1]) {
    StrBuf input = {0};
    for (size_t i = 0; i < glyph_count; ++i) {
        strbuf_append_text(&input, glyphs[i]);
        strbuf_append_text(&input, " ");
    }
    strbuf_append_text(&input, ps_name);
    int32_t counter = attempt;
    strbuf_append_bytes(&input, &counter, sizeof counter);
    uint8_t digest[16];
    tex_md5(input.data, input.length, digest);
    strbuf_free(&input);
    /* letter i is 'A' plus the sum of the thirteen digest bytes from i on (the digest taken round), modulo 26 */
    for (int i = 0; i < T1_TAG_LENGTH; ++i) {
        int sum = 0;
        for (int k = 0; k < 13; ++k) {
            sum += digest[(i + k) % 16];
        }
        tag[i] = (char)('A' + sum % 26);
    }
    tag[T1_TAG_LENGTH] = 0;
}

/* ---- the file: segments ---- */

typedef struct {
    StrBuf clear;                    /* the ASCII segments before the first binary one */
    StrBuf encrypted;                /* the binary segments, one after the other */
} T1Parts;

static bool split_pfb(const uint8_t *pfb, size_t length, const char *file_name, T1Parts *parts, char *error, size_t error_cap) {
    size_t pos = 0;
    int phase = 0;                  /* 0 clear text, 1 binary, 2 after the binary part */
    bool ended = false;
    while (pos < length && !ended) {
        if (pfb[pos] != 0x80) {
            return fail(error, error_cap, file_name, "not a .pfb file: no segment header at byte %zu", pos);
        }
        if (length - pos < 2) {
            return fail(error, error_cap, file_name, "the file ends inside a segment header");
        }
        int type = pfb[pos + 1];
        if (type == 3) {
            ended = true;
            break;
        }
        if (type != 1 && type != 2) {
            return fail(error, error_cap, file_name, "unknown segment type %d at byte %zu", type, pos);
        }
        if (length - pos < 6) {
            return fail(error, error_cap, file_name, "the file ends inside a segment header");
        }
        size_t segment_length = (size_t)pfb[pos + 2] | (size_t)pfb[pos + 3] << 8 | (size_t)pfb[pos + 4] << 16 | (size_t)pfb[pos + 5] << 24;
        if (segment_length > length - pos - 6) {
            return fail(error, error_cap, file_name, "a segment of %zu bytes at byte %zu runs past the end of the file (%zu bytes)", segment_length, pos, length);
        }
        const uint8_t *data = pfb + pos + 6;
        if (type == 1) {
            if (phase == 0) {
                strbuf_append_bytes(&parts->clear, data, segment_length);
            }
            if (phase == 1) {
                phase = 2;
            }
        } else {
            if (phase == 0) {
                phase = 1;
            }
            if (phase == 1) {
                strbuf_append_bytes(&parts->encrypted, data, segment_length);
            }
        }
        pos += 6 + segment_length;
    }
    if (parts->clear.length == 0) {
        return fail(error, error_cap, file_name, "no clear-text segment");
    }
    if (parts->encrypted.length < 4) {
        return fail(error, error_cap, file_name, "no encrypted segment");
    }
    return true;
}

/* ---- lines ---- */

static bool is_blank(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\f' || c == '\v';
}

/* The next line of d[0..n): its bytes are d[*first .. *last), the terminator (CR, LF or CR LF) is skipped. */
static void next_line(const uint8_t *d, size_t n, size_t *pos, size_t *first, size_t *last) {
    size_t at = *pos;
    *first = at;
    while (at < n && d[at] != '\n' && d[at] != '\r') {
        at += 1;
    }
    *last = at;
    if (at < n) {
        if (d[at] == '\r' && at + 1 < n && d[at + 1] == '\n') {
            at += 2;
        } else {
            at += 1;
        }
    }
    *pos = at;
}

/* A line with every run of white space made one space and the ends trimmed, as a C string in `out`. */
static void squeeze(const uint8_t *d, size_t first, size_t last, StrBuf *out) {
    out->length = 0;
    bool pending_space = false;
    for (size_t i = first; i < last; ++i) {
        if (is_blank(d[i])) {
            if (out->length > 0) {
                pending_space = true;
            }
            continue;
        }
        if (pending_space) {
            strbuf_append_bytes(out, " ", 1);
            pending_space = false;
        }
        strbuf_append_bytes(out, &d[i], 1);
    }
    strbuf_append_bytes(out, "", 1);
    out->length -= 1;               /* (the terminating NUL is in the buffer but not in the length) */
}

static bool starts_with(const StrBuf *line, const char *prefix) {
    size_t n = strlen(prefix);
    return line->length >= n && memcmp(line->data, prefix, n) == 0;
}

/* "/UniqueID 5000790 def": the identifier of the original font, which a subset must not keep. (A line that goes on from
 * "/UniqueID known{dup", in the code that tests for it, starts the same way and is kept.) */
static bool is_unique_id_line(const StrBuf *line) {
    if (!starts_with(line, "/UniqueID ")) {
        return false;
    }
    return line->data[10] >= '0' && line->data[10] <= '9';
}

static bool ends_with_word(const StrBuf *line, const char *word) {
    size_t n = strlen(word);
    if (line->length < n) {
        return false;
    }
    if (memcmp(line->data + line->length - n, word, n) != 0) {
        return false;
    }
    if (line->length == n) {
        return true;
    }
    return line->data[line->length - n - 1] == ' ';
}

static const char *find_text(const StrBuf *line, const char *needle) {
    return strstr((const char *)line->data, needle);
}

/* ---- the clear-text part ---- */

static void encoding_names_free(char *names[256]) {
    for (int c = 0; c < 256; ++c) {
        free(names[c]);
        names[c] = NULL;
    }
}

/* "dup 65 /A put" (also "dup 65/A put") read from `text` as often as it goes: sets names[]. Returns false on a code over 255. */
static bool read_encoding_entries(const char *text, char *names[256], char *error, size_t error_cap, const char *file_name) {
    const char *p = text;
    for (;;) {
        const char *dup = strstr(p, "dup");
        if (dup == NULL) {
            return true;
        }
        const char *q = dup + 3;
        if (dup != text && dup[-1] != ' ') {
            p = q;
            continue;
        }
        int copy_used = 0;
        int copy_from = 0;
        int copy_count = 0;
        int copy_to = 0;
        if (sscanf(dup, "dup dup %d %d getinterval %d exch putinterval%n", &copy_from, &copy_count, &copy_to, &copy_used) == 3 && copy_used > 0) {
            /* a font whose encoding repeats a stretch of itself: the interval of the array is copied to another place */
            if (copy_from < 0 || copy_count < 0 || copy_to < 0 || copy_from + copy_count > 256 || copy_to + copy_count > 256) {
                return fail(error, error_cap, file_name, "/Encoding copies an interval outside the array");
            }
            char *moved[256];
            for (int k = 0; k < copy_count; ++k) {
                moved[k] = NULL;
                if (names[copy_from + k] != NULL) {
                    moved[k] = xstrndup(names[copy_from + k], strlen(names[copy_from + k]));
                }
            }
            for (int k = 0; k < copy_count; ++k) {
                free(names[copy_to + k]);
                names[copy_to + k] = moved[k];
            }
            p = dup + copy_used;
            continue;
        }
        copy_used = 0;
        int element_to = 0;
        int element_from = 0;
        if (sscanf(dup, "dup dup %d exch %d get put%n", &element_to, &element_from, &copy_used) == 2 && copy_used > 0) {
            /* the glyph of one code is the glyph of another */
            if (element_to < 0 || element_to > 255 || element_from < 0 || element_from > 255) {
                return fail(error, error_cap, file_name, "/Encoding copies an element outside the array");
            }
            char *moved_name = NULL;
            if (names[element_from] != NULL) {
                moved_name = xstrndup(names[element_from], strlen(names[element_from]));
            }
            free(names[element_to]);
            names[element_to] = moved_name;
            p = dup + copy_used;
            continue;
        }
        while (*q == ' ') {
            q += 1;
        }
        if (*q < '0' || *q > '9') {
            p = q;
            continue;
        }
        long code = 0;
        while (*q >= '0' && *q <= '9') {
            code = code * 10 + (*q - '0');
            if (code > 100000) {
                break;
            }
            q += 1;
        }
        if (code > 255) {
            return fail(error, error_cap, file_name, "/Encoding gives a glyph the code %ld", code);
        }
        while (*q == ' ') {
            q += 1;
        }
        if (*q != '/') {
            p = q;
            continue;
        }
        q += 1;
        const char *start = q;
        while (*q != 0 && *q != ' ') {
            q += 1;
        }
        size_t name_length = (size_t)(q - start);
        if (name_length == 0 || name_length >= T1_NAME_MAX) {
            return fail(error, error_cap, file_name, "/Encoding has a glyph name of %zu characters", name_length);
        }
        free(names[code]);
        names[code] = NULL;
        if (!(name_length == 7 && memcmp(start, ".notdef", 7) == 0)) {
            names[code] = xstrndup(start, name_length);
        }
        p = q;
    }
}

static void encoding_names_standard(char *names[256]) {
    standard_names_fill();
    for (int c = 0; c < 256; ++c) {
        free(names[c]);
        names[c] = NULL;
        if (standard_names[c] != NULL) {
            names[c] = xstrndup(standard_names[c], strlen(standard_names[c]));
        }
    }
}

/* Walks the clear-text part. With a request, the subset's text goes to `out`; without one, only the encoding is read. */
static bool walk_clear(const StrBuf *clear, const char *file_name, const T1Request *request, StrBuf *out, char *names[256], char *error, size_t error_cap) {
    StrBuf line = {0};
    size_t pos = 0;
    bool saw_encoding = false;
    bool saw_eexec = false;
    bool ok = true;
    while (ok && pos < clear->length) {
        size_t first = 0;
        size_t last = 0;
        next_line(clear->data, clear->length, &pos, &first, &last);
        squeeze(clear->data, first, last, &line);
        if (line.length == 0) {
            continue;
        }
        if (starts_with(&line, "/Encoding")) {
            saw_encoding = true;
            const char *rest = (const char *)line.data + 9;
            while (*rest == ' ') {
                rest += 1;
            }
            if (strncmp(rest, "StandardEncoding", 16) == 0) {
                encoding_names_standard(names);
                if (out != NULL) {
                    strbuf_append_bytes(out, line.data, line.length);
                    strbuf_append_text(out, "\n");
                }
                continue;
            }
            for (int c = 0; c < 256; ++c) {
                free(names[c]);
                names[c] = NULL;
            }
            bool finished = false;
            ok = read_encoding_entries(rest, names, error, error_cap, file_name);
            finished = ends_with_word(&line, "def");
            while (ok && !finished) {
                if (pos >= clear->length) {
                    ok = fail(error, error_cap, file_name, "the /Encoding array does not end");
                    break;
                }
                next_line(clear->data, clear->length, &pos, &first, &last);
                squeeze(clear->data, first, last, &line);
                if (line.length == 0) {
                    continue;
                }
                ok = read_encoding_entries((const char *)line.data, names, error, error_cap, file_name);
                finished = ends_with_word(&line, "def");
            }
            if (ok && out != NULL) {
                strbuf_append_text(out, "/Encoding 256 array\n0 1 255 {1 index exch /.notdef put} for\n");
                size_t entries = 0;
                for (size_t g = 0; g < request->glyph_count; ++g) {
                    for (int c = 0; c < 256; ++c) {
                        if (names[c] != NULL && strcmp(names[c], request->glyphs[g]) == 0) {
                            strbuf_printf(out, "dup %d /%s put\n", c, request->glyphs[g]);
                            entries += 1;
                            break;
                        }
                    }
                }
                if (entries == 0) {
                    /* none of the glyphs is in the program's encoding: pdfTeX writes one entry all the same (for Acrobat 5) */
                    strbuf_append_text(out, "dup 0 /.notdef put\n");
                }
                strbuf_append_text(out, "readonly def\n");
            }
            continue;
        }
        if (out == NULL) {
            continue;
        }
        if (is_unique_id_line(&line)) {
            continue;
        }
        if (starts_with(&line, "/FontName")) {
            strbuf_printf(out, "/FontName /%s+%s def\n", request->tag, request->ps_name);
            continue;
        }
        if (request->has_matrix && starts_with(&line, "/FontMatrix")) {
            const char *open = strchr((const char *)line.data, '[');
            const char *close = NULL;
            if (open != NULL) {
                close = strchr(open, ']');
            }
            if (open == NULL || close == NULL) {
                ok = fail(error, error_cap, file_name, "cannot read the /FontMatrix of the font");
                break;
            }
            strbuf_append_bytes(out, line.data, (size_t)(open - (const char *)line.data));
            strbuf_printf(out, "[%g 0 %g 0.001 0 0 ]", 0.001 * request->extend, 0.001 * request->slant);
            strbuf_append_text(out, close + 1);
            strbuf_append_text(out, "\n");
            continue;
        }
        if (request->has_matrix && request->slant != 0.0 && starts_with(&line, "/ItalicAngle ")) {
            /* a slanted font leans further: the angle gets the slant taken off it */
            char *rest = NULL;
            double angle = strtod((const char *)line.data + 13, &rest);
            if (rest == (const char *)line.data + 13) {
                ok = fail(error, error_cap, file_name, "cannot read the /ItalicAngle of the font");
                break;
            }
            double slanted = angle - atan(request->slant) * 180.0 / 3.14159265358979323846;
            strbuf_printf(out, "/ItalicAngle %g%s\n", slanted, rest);
            continue;
        }
        if (find_text(&line, "currentfile eexec") != NULL) {
            saw_eexec = true;
        }
        strbuf_append_bytes(out, line.data, line.length);
        strbuf_append_text(out, "\n");
    }
    strbuf_free(&line);
    if (!ok) {
        return false;
    }
    if (!saw_encoding) {
        return fail(error, error_cap, file_name, "the clear-text part has no /Encoding");
    }
    if (out != NULL && !saw_eexec) {
        return fail(error, error_cap, file_name, "the clear-text part has no \"currentfile eexec\"");
    }
    return true;
}

bool t1_builtin_encoding(const uint8_t *pfb, size_t pfb_length, const char *file_name, char *names[256], char *error, size_t error_cap) {
    T1Parts parts = {{0}, {0}};
    for (int c = 0; c < 256; ++c) {
        names[c] = NULL;
    }
    bool ok = split_pfb(pfb, pfb_length, file_name, &parts, error, error_cap);
    if (ok) {
        ok = walk_clear(&parts.clear, file_name, NULL, NULL, names, error, error_cap);
    }
    strbuf_free(&parts.clear);
    strbuf_free(&parts.encrypted);
    if (!ok) {
        encoding_names_free(names);
    }
    return ok;
}

/* ---- the private part ---- */

typedef struct {
    char name[T1_NAME_MAX];         /* a glyph's name; empty for a subroutine */
    const uint8_t *data;            /* the charstring, still encrypted, inside the decrypted private part */
    size_t length;
    char rd[T1_TOKEN_MAX];          /* the token that introduces the bytes (RD or -|) */
    char tail[T1_TAIL_MAX];         /* what follows the bytes on the line (" NP", " ND", "|", "|-"), squeezed */
    bool present;
} Entry;

typedef struct {
    StrBuf pre;                      /* before the /Subrs array (or before /CharStrings when there is none) */
    char subrs_suffix[T1_SUFFIX_MAX];   /* the rest of the /Subrs line after the count (" array") */
    StrBuf mid;                      /* between the subroutines and the /CharStrings line */
    char cs_suffix[T1_SUFFIX_MAX];      /* the rest of the /CharStrings line after the count (" dict dup begin") */
    StrBuf post;                     /* after the charstrings */
    bool has_subrs;
    Entry *subrs;
    size_t subr_count;
    Entry *glyphs;
    size_t glyph_count, glyph_capacity;
    long cs_declared;
    long len_iv;
} Private;

static void private_free(Private *p) {
    strbuf_free(&p->pre);
    strbuf_free(&p->mid);
    strbuf_free(&p->post);
    free(p->subrs);
    free(p->glyphs);
    p->subrs = NULL;
    p->glyphs = NULL;
}

/* One `dup N len RD <bytes> NP` (a subroutine) or `/name len RD <bytes> ND` (a glyph) at the start of a line. *found is false,
 * and *pos unchanged, when the line is something else. */
static bool read_entry(const uint8_t *d, size_t n, size_t *pos, bool is_subr, Entry *entry, long *index, bool *found, const char *file_name,
                       char *error, size_t error_cap) {
    size_t p = *pos;
    *found = false;
    while (p < n && (is_blank(d[p]) || d[p] == '\r' || d[p] == '\n')) {
        p += 1;
    }
    memset(entry, 0, sizeof *entry);
    if (is_subr) {
        if (n - p < 4 || memcmp(d + p, "dup", 3) != 0 || !is_blank(d[p + 3])) {
            return true;
        }
        p += 3;
        while (p < n && is_blank(d[p])) {
            p += 1;
        }
        if (p >= n || d[p] < '0' || d[p] > '9') {
            return true;
        }
        long value = 0;
        while (p < n && d[p] >= '0' && d[p] <= '9') {
            value = value * 10 + (d[p] - '0');
            if (value > T1_ENTRIES_MAX) {
                return fail(error, error_cap, file_name, "a subroutine index is too large");
            }
            p += 1;
        }
        *index = value;
    } else {
        if (p >= n || d[p] != '/') {
            return true;
        }
        p += 1;
        size_t name_start = p;
        while (p < n && !is_blank(d[p]) && d[p] != '\r' && d[p] != '\n') {
            p += 1;
        }
        size_t name_length = p - name_start;
        if (name_length == 0 || name_length >= T1_NAME_MAX) {
            return fail(error, error_cap, file_name, "a glyph name of %zu characters in /CharStrings", name_length);
        }
        memcpy(entry->name, d + name_start, name_length);
        entry->name[name_length] = 0;
    }
    while (p < n && is_blank(d[p])) {
        p += 1;
    }
    if (p >= n || d[p] < '0' || d[p] > '9') {
        if (is_subr) {
            return fail(error, error_cap, file_name, "a subroutine has no length");
        }
        return fail(error, error_cap, file_name, "glyph %s has no length", entry->name);
    }
    size_t length = 0;
    while (p < n && d[p] >= '0' && d[p] <= '9') {
        length = length * 10 + (size_t)(d[p] - '0');
        if (length > n) {
            return fail(error, error_cap, file_name, "a charstring of more than %zu bytes cannot fit in the font", n);
        }
        p += 1;
    }
    while (p < n && is_blank(d[p])) {
        p += 1;
    }
    size_t token_start = p;
    while (p < n && !is_blank(d[p]) && d[p] != '\r' && d[p] != '\n') {
        p += 1;
    }
    size_t token_length = p - token_start;
    if (token_length == 0 || token_length >= T1_TOKEN_MAX) {
        return fail(error, error_cap, file_name, "a charstring is not introduced by RD or -|");
    }
    memcpy(entry->rd, d + token_start, token_length);
    entry->rd[token_length] = 0;
    if (p >= n) {
        return fail(error, error_cap, file_name, "the file ends inside a charstring header");
    }
    p += 1;                         /* the one character after the token */
    if (length > n - p) {
        return fail(error, error_cap, file_name, "a charstring of %zu bytes runs past the end of the private part", length);
    }
    entry->data = d + p;
    entry->length = length;
    p += length;
    size_t tail_start = p;
    while (p < n && d[p] != '\n' && d[p] != '\r') {
        p += 1;
    }
    /* what follows the bytes on the line, with each run of blanks made one blank and the end trimmed (a blank at the
     * start stays: " NP" is written after the bytes as it was read) */
    size_t tail_length = 0;
    bool pending_blank = false;
    for (size_t k = tail_start; k < p; ++k) {
        if (is_blank(d[k])) {
            pending_blank = true;
            continue;
        }
        if (pending_blank) {
            if (tail_length >= T1_TAIL_MAX - 1) {
                return fail(error, error_cap, file_name, "text of more than %d characters after a charstring", T1_TAIL_MAX - 2);
            }
            entry->tail[tail_length] = ' ';
            tail_length += 1;
            pending_blank = false;
        }
        if (tail_length >= T1_TAIL_MAX - 1) {
            return fail(error, error_cap, file_name, "text of more than %d characters after a charstring", T1_TAIL_MAX - 2);
        }
        entry->tail[tail_length] = (char)d[k];
        tail_length += 1;
    }
    entry->tail[tail_length] = 0;
    if (p < n) {
        if (d[p] == '\r' && p + 1 < n && d[p + 1] == '\n') {
            p += 2;
        } else {
            p += 1;
        }
    }
    entry->present = true;
    *pos = p;
    *found = true;
    return true;
}

/* The count after "/Subrs" or "/CharStrings" in a squeezed line: its value, and where the rest of the line starts. */
static bool read_count(const char *after_keyword, long *count, const char **rest) {
    const char *p = after_keyword;
    while (*p == ' ') {
        p += 1;
    }
    if (*p < '0' || *p > '9') {
        return false;
    }
    long value = 0;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        if (value > 100000000) {
            return false;
        }
        p += 1;
    }
    *count = value;
    *rest = p;
    return true;
}

static bool glyph_add(Private *p, const Entry *entry) {
    if (p->glyph_count >= T1_ENTRIES_MAX) {
        return false;
    }
    if (p->glyph_count == p->glyph_capacity) {
        size_t wanted = p->glyph_capacity;
        if (wanted == 0) {
            wanted = 256;
        } else {
            wanted *= 2;
        }
        p->glyphs = xrealloc(p->glyphs, wanted * sizeof *p->glyphs);
        p->glyph_capacity = wanted;
    }
    p->glyphs[p->glyph_count] = *entry;
    p->glyph_count += 1;
    return true;
}

static bool walk_private(const uint8_t *d, size_t n, const char *file_name, Private *p, char *error, size_t error_cap) {
    StrBuf line = {0};
    size_t pos = 4;                 /* the four random bytes that start the eexec part are not kept */
    int section = 0;                /* 0 before /Subrs, 1 between /Subrs and /CharStrings, 2 after the charstrings start */
    bool ok = true;
    p->len_iv = 4;
    while (ok && pos < n) {
        size_t first = 0;
        size_t last = 0;
        next_line(d, n, &pos, &first, &last);
        squeeze(d, first, last, &line);
        if (line.length == 0) {
            continue;
        }
        StrBuf *target = &p->pre;
        if (section == 1) {
            target = &p->mid;
        }
        if (section == 2) {
            target = &p->post;
        }
        const char *keyword = find_text(&line, "/Subrs");
        if (keyword != NULL && section == 0 && !p->has_subrs) {
            long count = 0;
            const char *rest = NULL;
            if (!read_count(keyword + 6, &count, &rest)) {
                ok = fail(error, error_cap, file_name, "/Subrs has no count");
                break;
            }
            if (count > T1_ENTRIES_MAX) {
                ok = fail(error, error_cap, file_name, "/Subrs holds %ld subroutines, more than the %d that are read", count, T1_ENTRIES_MAX);
                break;
            }
            strbuf_append_bytes(&p->pre, line.data, (size_t)(keyword - (const char *)line.data));
            if (strlen(rest) >= T1_SUFFIX_MAX) {
                ok = fail(error, error_cap, file_name, "text after the count of /Subrs is too long");
                break;
            }
            memcpy(p->subrs_suffix, rest, strlen(rest) + 1);
            p->has_subrs = true;
            p->subr_count = (size_t)count;
            p->subrs = xcalloc(p->subr_count + 1, sizeof *p->subrs);
            for (;;) {
                Entry entry;
                long index = 0;
                bool found = false;
                ok = read_entry(d, n, &pos, true, &entry, &index, &found, file_name, error, error_cap);
                if (!ok || !found) {
                    break;
                }
                if (index >= count) {
                    ok = fail(error, error_cap, file_name, "subroutine %ld is out of range: /Subrs declares %ld", index, count);
                    break;
                }
                p->subrs[index] = entry;
            }
            section = 1;
            continue;
        }
        keyword = find_text(&line, "/CharStrings");
        if (keyword != NULL && section <= 1) {
            long count = 0;
            const char *rest = NULL;
            if (!read_count(keyword + 12, &count, &rest)) {
                ok = fail(error, error_cap, file_name, "/CharStrings has no count");
                break;
            }
            strbuf_append_bytes(target, line.data, (size_t)(keyword - (const char *)line.data));
            if (strlen(rest) >= T1_SUFFIX_MAX) {
                ok = fail(error, error_cap, file_name, "text after the count of /CharStrings is too long");
                break;
            }
            memcpy(p->cs_suffix, rest, strlen(rest) + 1);
            p->cs_declared = count;
            for (;;) {
                Entry entry;
                long index = 0;
                bool found = false;
                ok = read_entry(d, n, &pos, false, &entry, &index, &found, file_name, error, error_cap);
                if (!ok || !found) {
                    break;
                }
                if (!glyph_add(p, &entry)) {
                    ok = fail(error, error_cap, file_name, "/CharStrings holds more than %d glyphs", T1_ENTRIES_MAX);
                    break;
                }
            }
            section = 2;
            continue;
        }
        if (is_unique_id_line(&line)) {
            continue;
        }
        keyword = find_text(&line, "/lenIV");
        if (keyword != NULL) {
            long value = 0;
            const char *rest = NULL;
            const char *digits = keyword + 6;
            while (*digits == ' ') {
                digits += 1;
            }
            if (*digits == '-') {
                p->len_iv = -1;
            } else if (read_count(digits, &value, &rest)) {
                p->len_iv = value;
            }
        }
        strbuf_append_bytes(target, line.data, line.length);
        strbuf_append_text(target, "\n");
        if (section == 2 && starts_with(&line, "mark currentfile closefile")) {
            break;
        }
    }
    strbuf_free(&line);
    if (!ok) {
        return false;
    }
    if (section != 2) {
        return fail(error, error_cap, file_name, "the private part has no /CharStrings");
    }
    if ((long)p->glyph_count != p->cs_declared) {
        return fail(error, error_cap, file_name, "/CharStrings declares %ld glyphs and holds %zu", p->cs_declared, p->glyph_count);
    }
    if (p->len_iv < 0 || p->len_iv > 16) {
        return fail(error, error_cap, file_name, "/lenIV %ld is not supported", p->len_iv);
    }
    return true;
}

/* ---- marking: what the charstrings of the glyphs asked for reach ---- */

typedef struct {
    const Private *priv;
    const char *file_name;
    char *error;
    size_t error_cap;
    bool *glyph_used;
    bool *subr_used;
    long subr_max;
    long stack[CS_STACK_MAX];
    int top;
    long hint_result;              /* value transferred from OtherSubr 3 by pop, shared by the font scan */
    long budget_bytes;              /* charstring bytes that may still be read: a font whose subroutines call each other without end stops here */
    const char *context;            /* the glyph being read, for the messages */
    const char **sorted_names;      /* the glyph names, sorted, with the index of each */
    size_t *sorted_index;
} Marker;

static bool mark_glyph(Marker *m, size_t index);

static bool cs_push(Marker *m, long value) {
    if (m->top >= CS_STACK_MAX) {
        return fail(m->error, m->error_cap, m->file_name, "glyph %s: the charstring stack overflows", m->context);
    }
    m->stack[m->top] = value;
    m->top += 1;
    return true;
}

static bool mark_subr(Marker *m, long index, int depth);

static bool glyph_find(const Marker *m, const char *name, size_t *index) {
    size_t low = 0;
    size_t high = m->priv->glyph_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = strcmp(name, m->sorted_names[middle]);
        if (order == 0) {
            *index = m->sorted_index[middle];
            return true;
        }
        if (order < 0) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return false;
}

/* Reads one charstring (decrypted here) and marks what it calls. */
static bool scan_charstring(Marker *m, const Entry *entry, int depth) {
    long skip = m->priv->len_iv;
    m->budget_bytes -= (long)entry->length;
    if (m->budget_bytes < 0) {
        return fail(m->error, m->error_cap, m->file_name, "glyph %s: the subroutines call each other so often that reading them takes too long", m->context);
    }
    if (entry->length < (size_t)skip) {
        return fail(m->error, m->error_cap, m->file_name, "glyph %s: a charstring of %zu bytes is shorter than /lenIV", m->context, entry->length);
    }
    uint8_t *plain = xmalloc(entry->length + 1);
    decrypt_bytes(entry->data, entry->length, KEY_CHARSTRING, plain);
    const uint8_t *code = plain + skip;
    size_t n = entry->length - (size_t)skip;
    size_t i = 0;
    bool ok = true;
    while (ok && i < n) {
        int b = code[i];
        i += 1;
        if (b >= 32) {
            long value = 0;
            if (b <= 246) {
                value = b - 139;
            } else if (b <= 250) {
                if (i >= n) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: a charstring ends inside a number", m->context);
                    break;
                }
                value = (b - 247) * 256 + code[i] + 108;
                i += 1;
            } else if (b <= 254) {
                if (i >= n) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: a charstring ends inside a number", m->context);
                    break;
                }
                value = -(b - 251) * 256 - code[i] - 108;
                i += 1;
            } else {
                if (n - i < 4) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: a charstring ends inside a number", m->context);
                    break;
                }
                uint32_t raw = (uint32_t)code[i] << 24 | (uint32_t)code[i + 1] << 16 | (uint32_t)code[i + 2] << 8 | (uint32_t)code[i + 3];
                value = (long)(int32_t)raw;
                i += 4;
            }
            ok = cs_push(m, value);
            continue;
        }
        switch (b) {
        case 1:                     /* hstem */
        case 3:                     /* vstem */
        case 4:                     /* vmoveto */
        case 5:                     /* rlineto */
        case 6:                     /* hlineto */
        case 7:                     /* vlineto */
        case 8:                     /* rrcurveto */
        case 9:                     /* closepath */
        case 13:                    /* hsbw */
        case 14:                    /* endchar */
        case 21:                    /* rmoveto */
        case 22:                    /* hmoveto */
        case 30:                    /* vhcurveto */
        case 31:                    /* hvcurveto */
            m->top = 0;
            break;
        case 11:                    /* return */
            break;
        case 10: {                  /* callsubr */
            if (m->top < 1) {
                ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: callsubr with an empty stack", m->context);
                break;
            }
            m->top -= 1;
            long subr = m->stack[m->top];
            ok = mark_subr(m, subr, depth + 1);
            break;
        }
        case 12: {                  /* escape */
            if (i >= n) {
                ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: a charstring ends after an escape", m->context);
                break;
            }
            int e = code[i];
            i += 1;
            switch (e) {
            case 0:                 /* dotsection */
            case 1:                 /* vstem3 */
            case 2:                 /* hstem3 */
            case 7:                 /* sbw */
            case 33:                /* setcurrentpoint */
                m->top = 0;
                break;
            case 6: {               /* seac: asb adx ady bchar achar */
                if (m->top < 5) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: seac with %d arguments", m->context, m->top);
                    break;
                }
                long base_code = m->stack[m->top - 2];
                long accent_code = m->stack[m->top - 1];
                m->top = 0;
                long codes[2] = { base_code, accent_code };
                for (int k = 0; k < 2 && ok; ++k) {
                    if (codes[k] < 0 || codes[k] > 255 || standard_names[codes[k]] == NULL) {
                        ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: seac names the character %ld, which has no standard glyph", m->context, codes[k]);
                        break;
                    }
                    size_t index = 0;
                    if (!glyph_find(m, standard_names[codes[k]], &index)) {
                        ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: seac names the glyph %s, which the font does not have", m->context, standard_names[codes[k]]);
                        break;
                    }
                    const char *saved_context = m->context;
                    int saved_top = m->top;
                    ok = mark_glyph(m, index);
                    m->context = saved_context;
                    m->top = saved_top;
                }
                break;
            }
            case 12: {              /* div */
                if (m->top < 2) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: div with fewer than two numbers", m->context);
                    break;
                }
                long divisor = m->stack[m->top - 1];
                long dividend = m->stack[m->top - 2];
                m->top -= 2;
                long quotient = 0;
                if (divisor != 0) {
                    quotient = dividend / divisor;
                }
                ok = cs_push(m, quotient);
                break;
            }
            case 16: {              /* callothersubr: arguments, count, procedure */
                if (m->top < 2) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: callothersubr needs a count and procedure", m->context);
                    break;
                }
                long count = m->stack[m->top - 2];
                long procedure = m->stack[m->top - 1];
                if (count < 0 || count > m->top - 2) {
                    ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: callothersubr argument count %ld exceeds the stack", m->context, count);
                    break;
                }
                int first = m->top - 2 - (int)count;
                if (procedure == 3 && count > 0) {
                    m->hint_result = m->stack[first];
                }
                m->top = first;
                break;
            }
            case 17:                /* pop: transfer the remembered hint selector */
                ok = cs_push(m, m->hint_result);
                break;
            default:
                ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: unknown charstring command 12 %d", m->context, e);
                break;
            }
            break;
        }
        default:
            ok = fail(m->error, m->error_cap, m->file_name, "glyph %s: unknown charstring command %d", m->context, b);
            break;
        }
    }
    free(plain);
    return ok;
}

static bool mark_subr(Marker *m, long index, int depth) {
    if (index < 0 || (size_t)index >= m->priv->subr_count || !m->priv->subrs[index].present) {
        return fail(m->error, m->error_cap, m->file_name, "glyph %s: subroutine %ld is not in the font (/Subrs declares %zu)", m->context, index, m->priv->subr_count);
    }
    if (depth > CS_DEPTH_MAX) {
        return fail(m->error, m->error_cap, m->file_name, "glyph %s: subroutines nested more than %d deep", m->context, CS_DEPTH_MAX);
    }
    m->subr_used[index] = true;
    if (index > m->subr_max) {
        m->subr_max = index;
    }
    /* A subroutine already marked is read again: what it calls can depend on the stack it is called with (the hint
     * replacement subroutine calls the subroutine whose number the caller pushed). */
    return scan_charstring(m, &m->priv->subrs[index], depth);
}

static bool mark_glyph(Marker *m, size_t index) {
    if (m->glyph_used[index]) {
        return true;
    }
    m->glyph_used[index] = true;
    m->context = m->priv->glyphs[index].name;
    m->top = 0;
    return scan_charstring(m, &m->priv->glyphs[index], 0);
}

typedef struct {
    const char *name;
    size_t index;
} NameIndex;

static int name_index_compare(const void *a, const void *b) {
    const NameIndex *x = a;
    const NameIndex *y = b;
    return strcmp(x->name, y->name);
}

/* ---- the subset ---- */

static void write_entry(StrBuf *out, const Entry *entry) {
    strbuf_append_bytes(out, entry->data, entry->length);
    const char *tail = entry->tail;
    /* the blanks of the line are squeezed from one character to the next, so a blank after the bytes joins a blank that ends them */
    if (entry->length > 0 && entry->data[entry->length - 1] == ' ' && tail[0] == ' ') {
        tail += 1;
    }
    strbuf_append_text(out, tail);
    strbuf_append_text(out, "\n");
}

/* The names of /CharSet (T1Subset.charset): the union of the names asked for (sorted, each once) and the glyphs marked, but
 * .notdef, merged in strcmp order. */
static void charset_names(const T1Request *request, const char *const *sorted_names, const size_t *sorted_index, const bool *glyph_used,
                          size_t glyph_count, T1Subset *out) {
    StrBuf blob = {0};
    size_t count = 0;
    size_t a = 0;
    size_t b = 0;
    for (;;) {
        /* the next marked glyph, .notdef left out (a font embedded whole lists the names asked for alone, pdfTeX's gl_tree) */
        while (b < glyph_count && (request->all_glyphs || !glyph_used[sorted_index[b]] || strcmp(sorted_names[b], ".notdef") == 0)) {
            b += 1;
        }
        const char *name = NULL;
        if (a < request->glyph_count && b < glyph_count) {
            int order = strcmp(request->glyphs[a], sorted_names[b]);
            if (order < 0) {
                name = request->glyphs[a];
                a += 1;
            } else if (order > 0) {
                name = sorted_names[b];
                b += 1;
            } else {
                name = request->glyphs[a];
                a += 1;
                b += 1;
            }
        } else if (a < request->glyph_count) {
            name = request->glyphs[a];
            a += 1;
        } else if (b < glyph_count) {
            name = sorted_names[b];
            b += 1;
        } else {
            break;
        }
        strbuf_append_bytes(&blob, name, strlen(name) + 1);
        count += 1;
    }
    out->charset = (char *)blob.data;
    out->charset_count = count;
}

static bool subset_private(const uint8_t *d, size_t n, const T1Request *request, StrBuf *plain, T1Subset *out, char *error, size_t error_cap) {
    const char *file_name = request->file_name;
    Private priv;
    memset(&priv, 0, sizeof priv);
    NameIndex *sorted = NULL;
    const char **sorted_names = NULL;
    size_t *sorted_index = NULL;
    bool *glyph_used = NULL;
    bool *subr_used = NULL;
    bool ok = walk_private(d, n, file_name, &priv, error, error_cap);
    if (ok) {
        sorted = xcalloc(priv.glyph_count + 1, sizeof *sorted);
        sorted_names = xcalloc(priv.glyph_count + 1, sizeof *sorted_names);
        sorted_index = xcalloc(priv.glyph_count + 1, sizeof *sorted_index);
        glyph_used = xcalloc(priv.glyph_count + 1, sizeof *glyph_used);
        subr_used = xcalloc(priv.subr_count + 1, sizeof *subr_used);
        for (size_t g = 0; g < priv.glyph_count; ++g) {
            sorted[g].name = priv.glyphs[g].name;
            sorted[g].index = g;
        }
        qsort(sorted, priv.glyph_count, sizeof *sorted, name_index_compare);
        for (size_t g = 0; g < priv.glyph_count; ++g) {
            sorted_names[g] = sorted[g].name;
            sorted_index[g] = sorted[g].index;
        }
        Marker marker;
        memset(&marker, 0, sizeof marker);
        marker.priv = &priv;
        marker.file_name = file_name;
        marker.error = error;
        marker.error_cap = error_cap;
        marker.glyph_used = glyph_used;
        marker.subr_used = subr_used;
        marker.subr_max = -1;
        marker.hint_result = 3;
        marker.budget_bytes = 50000000;
        marker.sorted_names = sorted_names;
        marker.sorted_index = sorted_index;
        marker.context = ".notdef";
        /* the first four subroutines are always kept (flex and hint replacement), without reading them */
        for (size_t s = 0; s < 4 && s < priv.subr_count; ++s) {
            if (priv.subrs[s].present) {
                subr_used[s] = true;
                if ((long)s > marker.subr_max) {
                    marker.subr_max = (long)s;
                }
            }
        }
        size_t index = 0;
        if (request->all_glyphs) {
            /* pdfTeX's t1_mark_glyphs for a font an included figure embeds whole: every charstring and every subroutine, unread */
            for (size_t g = 0; g < priv.glyph_count; ++g) {
                glyph_used[g] = true;
            }
            for (size_t s = 0; s < priv.subr_count; ++s) {
                if (priv.subrs[s].present) {
                    subr_used[s] = true;
                }
            }
            marker.subr_max = (long)priv.subr_count - 1;
        }
        if (!request->all_glyphs && glyph_find(&marker, ".notdef", &index)) {
            ok = mark_glyph(&marker, index);
        }
        for (size_t g = 0; ok && !request->all_glyphs && g < request->glyph_count; ++g) {
            if (glyph_find(&marker, request->glyphs[g], &index)) {
                ok = mark_glyph(&marker, index);
            }
            /* a glyph the font does not have is left out: the character shows as .notdef (pdfTeX warns and goes on) */
        }
        if (ok) {
            strbuf_append_bytes(plain, "\0\0\0\0", 4);
            strbuf_append_bytes(plain, priv.pre.data, priv.pre.length);
            if (priv.has_subrs) {
                strbuf_printf(plain, "/Subrs %ld%s\n", marker.subr_max + 1, priv.subrs_suffix);
                const char *rd = "RD";
                const char *np = "NP";
                for (size_t s = 0; s < priv.subr_count; ++s) {
                    if (priv.subrs[s].present) {
                        rd = priv.subrs[s].rd;
                        np = priv.subrs[s].tail;
                        while (*np == ' ') {
                            np += 1;
                        }
                        break;
                    }
                }
                for (long s = 0; s <= marker.subr_max; ++s) {
                    const Entry *entry = &priv.subrs[s];
                    if (entry->present && subr_used[s]) {
                        strbuf_printf(plain, "dup %ld %zu %s ", s, entry->length, entry->rd);
                        write_entry(plain, entry);
                        continue;
                    }
                    /* an unused subroutine becomes a lone `return`, so that the numbering stays */
                    uint8_t dummy_plain[32];
                    uint8_t dummy_cipher[32];
                    size_t lead = (size_t)priv.len_iv;
                    memset(dummy_plain, 0, sizeof dummy_plain);
                    dummy_plain[lead] = 11;
                    encrypt_bytes(dummy_plain, lead + 1, KEY_CHARSTRING, dummy_cipher);
                    strbuf_printf(plain, "dup %ld %zu %s ", s, lead + 1, rd);
                    strbuf_append_bytes(plain, dummy_cipher, lead + 1);
                    strbuf_printf(plain, " %s\n", np);
                }
            }
            strbuf_append_bytes(plain, priv.mid.data, priv.mid.length);
            size_t kept = 0;
            for (size_t g = 0; g < priv.glyph_count; ++g) {
                if (glyph_used[g]) {
                    kept += 1;
                }
            }
            strbuf_printf(plain, "/CharStrings %zu%s\n", kept, priv.cs_suffix);
            for (size_t g = 0; g < priv.glyph_count; ++g) {
                if (glyph_used[g]) {
                    const Entry *entry = &priv.glyphs[g];
                    strbuf_printf(plain, "/%s %zu %s ", entry->name, entry->length, entry->rd);
                    write_entry(plain, entry);
                }
            }
            strbuf_append_bytes(plain, priv.post.data, priv.post.length);
            charset_names(request, sorted_names, sorted_index, glyph_used, priv.glyph_count, out);
        }
    }
    free(sorted);
    free(sorted_names);
    free(sorted_index);
    free(glyph_used);
    free(subr_used);
    private_free(&priv);
    return ok;
}

bool t1_subset(const uint8_t *pfb, size_t pfb_length, const T1Request *request, T1Subset *out, char *error, size_t error_cap) {
    standard_names_fill();
    memset(out, 0, sizeof *out);
    T1Parts parts = {{0}, {0}};
    StrBuf clear_out = {0};
    StrBuf plain = {0};
    char *names[256];
    for (int c = 0; c < 256; ++c) {
        names[c] = NULL;
    }
    bool ok = split_pfb(pfb, pfb_length, request->file_name, &parts, error, error_cap);
    if (ok) {
        ok = walk_clear(&parts.clear, request->file_name, request, &clear_out, names, error, error_cap);
    }
    uint8_t *private_plain = NULL;
    if (ok) {
        private_plain = xmalloc(parts.encrypted.length);
        decrypt_bytes(parts.encrypted.data, parts.encrypted.length, KEY_EEXEC, private_plain);
        ok = subset_private(private_plain, parts.encrypted.length, request, &plain, out, error, error_cap);
    }
    if (ok) {
        uint8_t *encrypted = xmalloc(plain.length + 1);
        encrypt_bytes(plain.data, plain.length, KEY_EEXEC, encrypted);
        out->length = clear_out.length + plain.length;
        out->data = xmalloc(out->length + 1);
        memcpy(out->data, clear_out.data, clear_out.length);
        memcpy(out->data + clear_out.length, encrypted, plain.length);
        out->length1 = clear_out.length;
        out->length2 = plain.length;
        out->length3 = 0;
        free(encrypted);
    }
    free(private_plain);
    encoding_names_free(names);
    strbuf_free(&clear_out);
    strbuf_free(&plain);
    strbuf_free(&parts.clear);
    strbuf_free(&parts.encrypted);
    return ok;
}

/* ---- the program read for its outlines (t1outline.c, roadmap 5.75) ---- */

const char *t1_standard_glyph_name(int code) {
    standard_names_fill();
    if (code < 0 || code > 255) {
        return NULL;
    }
    return standard_names[code];
}

static int charstring_name_compare(const void *a, const void *b) {
    const T1Charstring *x = a;
    const T1Charstring *y = b;
    return strcmp(x->name, y->name);
}

/* An entry's charstring decrypted, without its /lenIV bytes; false when it is shorter than those. */
static bool charstring_plain(const Entry *entry, long len_iv, T1Charstring *out) {
    if (entry->length < (size_t)len_iv) {
        return false;
    }
    uint8_t *plain = xmalloc(entry->length + 1);
    decrypt_bytes(entry->data, entry->length, KEY_CHARSTRING, plain);
    size_t length = entry->length - (size_t)len_iv;
    memmove(plain, plain + len_iv, length);
    out->code = plain;
    out->length = length;
    return true;
}

/* The six numbers of /FontMatrix in the clear-text part; [0.001 0 0 0.001 0 0] when it has none that can be read. */
static void read_font_matrix(const StrBuf *clear, double matrix[6]) {
    matrix[0] = 0.001;
    matrix[1] = 0.0;
    matrix[2] = 0.0;
    matrix[3] = 0.001;
    matrix[4] = 0.0;
    matrix[5] = 0.0;
    char *text = xmalloc(clear->length + 1);
    memcpy(text, clear->data, clear->length);
    text[clear->length] = 0;
    for (size_t i = 0; i < clear->length; ++i) {
        if (text[i] == 0) {
            text[i] = ' ';                  /* (strstr must see the whole part) */
        }
    }
    const char *at = strstr(text, "/FontMatrix");
    if (at == NULL) {
        free(text);
        return;
    }
    at += strlen("/FontMatrix");
    while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') {
        at += 1;
    }
    if (*at != '[' && *at != '{') {
        free(text);
        return;
    }
    at += 1;
    double values[6];
    for (int k = 0; k < 6; ++k) {
        char *end = NULL;
        values[k] = strtod(at, &end);
        if (end == at) {
            free(text);
            return;
        }
        at = end;
    }
    for (int k = 0; k < 6; ++k) {
        matrix[k] = values[k];
    }
    free(text);
}

bool t1_program_read(const uint8_t *pfb, size_t pfb_length, const char *file_name, T1Program *out, char *error, size_t error_cap) {
    standard_names_fill();
    memset(out, 0, sizeof *out);
    T1Parts parts = {{0}, {0}};
    Private priv;
    memset(&priv, 0, sizeof priv);
    bool ok = split_pfb(pfb, pfb_length, file_name, &parts, error, error_cap);
    uint8_t *private_plain = NULL;
    if (ok) {
        read_font_matrix(&parts.clear, out->matrix);
        private_plain = xmalloc(parts.encrypted.length);
        decrypt_bytes(parts.encrypted.data, parts.encrypted.length, KEY_EEXEC, private_plain);
        ok = walk_private(private_plain, parts.encrypted.length, file_name, &priv, error, error_cap);
    }
    if (ok) {
        out->subr_count = priv.subr_count;
        out->subrs = xcalloc(priv.subr_count + 1, sizeof *out->subrs);
        for (size_t i = 0; i < priv.subr_count && ok; ++i) {
            if (!priv.subrs[i].present) {
                continue;
            }
            if (!charstring_plain(&priv.subrs[i], priv.len_iv, &out->subrs[i])) {
                ok = fail(error, error_cap, file_name, "subroutine %zu is shorter than /lenIV", i);
            }
        }
    }
    if (ok) {
        out->glyph_count = priv.glyph_count;
        out->glyphs = xcalloc(priv.glyph_count + 1, sizeof *out->glyphs);
        for (size_t i = 0; i < priv.glyph_count && ok; ++i) {
            size_t name_length = strlen(priv.glyphs[i].name);
            char *name = xmalloc(name_length + 1);
            memcpy(name, priv.glyphs[i].name, name_length + 1);
            out->glyphs[i].name = name;
            if (!charstring_plain(&priv.glyphs[i], priv.len_iv, &out->glyphs[i])) {
                ok = fail(error, error_cap, file_name, "glyph %s is shorter than /lenIV", name);
            }
        }
    }
    if (ok) {
        qsort(out->glyphs, out->glyph_count, sizeof *out->glyphs, charstring_name_compare);
    }
    private_free(&priv);
    free(private_plain);
    strbuf_free(&parts.clear);
    strbuf_free(&parts.encrypted);
    if (!ok) {
        t1_program_free(out);
    }
    return ok;
}

const T1Charstring *t1_program_glyph(const T1Program *program, const char *name) {
    size_t low = 0;
    size_t high = program->glyph_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = strcmp(name, program->glyphs[middle].name);
        if (order == 0) {
            return &program->glyphs[middle];
        }
        if (order < 0) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return NULL;
}

void t1_program_free(T1Program *program) {
    for (size_t i = 0; i < program->subr_count; ++i) {
        free(program->subrs[i].code);
    }
    free(program->subrs);
    for (size_t i = 0; i < program->glyph_count; ++i) {
        free(program->glyphs[i].code);
        free((char *)program->glyphs[i].name);
    }
    free(program->glyphs);
    memset(program, 0, sizeof *program);
}
