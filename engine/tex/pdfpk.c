/* Bitmap (PK) fonts in the PDF (pdfpk.h): the PK files, and the Type 3 fonts pdfTeX's writet3.c makes of them. */
#define _POSIX_C_SOURCE 200809L
#include "pdfpk.h"
#include "mfont.h"
#include "tex.h"
#include "xalloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum {
    PK_TABLE_MAX = 4096,                    /* PK files kept (a document uses a handful) */
    PK_SIDE_MAX = 1 << 16,                  /* the largest width or height of a glyph taken */
    PK_BITS_MAX = 1 << 28                   /* the most pixels of one glyph */
};

typedef struct {
    char *name;
    long dpi;
    uint8_t *data;
    size_t length;
    char *path;                 /* where the file was found, or its name alone for one METAFONT made (the log's list of font files) */
} PkEntry;

struct PkTable {
    PkEntry *entries;
    size_t count;
    size_t cap;
};

void pk_table_free(PkTable *table) {
    if (table == NULL) {
        return;
    }
    for (size_t i = 0; i < table->count; i++) {
        free(table->entries[i].name);
        free(table->entries[i].data);
        free(table->entries[i].path);
    }
    free(table->entries);
    free(table);
}

bool pk_table_get(TexState *s, PkTable **table, TreeIndex **pk_tree, const char *name, long bdpi, long dpi, const uint8_t **data,
                  size_t *length) {
    *data = NULL;
    *length = 0;
    if (*table == NULL) {
        *table = xcalloc(1, sizeof **table);
    }
    PkTable *t = *table;
    uint8_t *bytes = NULL;
    size_t count = 0;
    bool have = false;
    /* kpathsea's kpse_find_pk: a PK file of the tree at that resolution, else mktexpk */
    char file[300];
    snprintf(file, sizeof file, "%s.%ldpk", name, dpi);
    char *path = NULL;
    char *found = tree_find_in(s, pk_tree, "fonts/pk", file);
    if (found == NULL) {
        /* (kpathsea's second bitmap spec: dpiDPI/NAME.pk, the layout of older trees) */
        char dpi_file[320];
        snprintf(dpi_file, sizeof dpi_file, "dpi%ld/%s.pk", dpi, name);
        found = tree_find_in(s, pk_tree, "fonts/pk", dpi_file);
    }
    if (found != NULL) {
        have = file_read_all(found, &bytes, &count);
        if (have) {
            manifest_note(s, found, bytes, count, false);
        } else {
            fprintf(stderr, "NuTeX: cannot read %s\n", found);
        }
        path = found;
    } else {
        path = xstrdup(file);
        const char *mode = NULL;
        MfontStatus made = mfont_pk(s, name, bdpi, dpi, &bytes, &count, &mode);
        switch (made) {
        case MFONT_MADE:
            have = true;
            break;
        case MFONT_NO_SOURCE:
            break;
        case MFONT_FAILED:
            break;
        }
    }
    if (!have) {
        free(path);
        return false;
    }
    /* the bytes found now replace those of an earlier lookup (a source in the working directory may have changed since) */
    for (size_t i = 0; i < t->count; i++) {
        PkEntry *e = &t->entries[i];
        if (e->dpi == dpi && strcmp(e->name, name) == 0) {
            free(e->data);
            e->data = bytes;
            e->length = count;
            free(e->path);
            e->path = path;
            *data = e->data;
            *length = e->length;
            return true;
        }
    }
    if (t->count >= PK_TABLE_MAX) {
        free(bytes);
        free(path);
        tex_unsupported(s, "more than %d bitmap (PK) fonts", PK_TABLE_MAX);
        return false;
    }
    t->entries = xgrow(t->entries, &t->cap, t->count + 1, sizeof *t->entries, 8);
    PkEntry *e = &t->entries[t->count];
    e->name = xstrdup(name);
    e->dpi = dpi;
    e->data = bytes;
    e->length = count;
    e->path = path;
    t->count += 1;
    *data = e->data;
    *length = e->length;
    return true;
}

const char *pk_table_path(const PkTable *table, const char *name, long dpi) {
    if (table == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < table->count; i++) {
        const PkEntry *e = &table->entries[i];
        if (e->dpi == dpi && strcmp(e->name, name) == 0) {
            return e->path;
        }
    }
    return NULL;
}

bool pk_table_find(const PkTable *table, const char *name, long dpi, const uint8_t **data, size_t *length) {
    *data = NULL;
    *length = 0;
    if (table == NULL) {
        return false;
    }
    for (size_t i = 0; i < table->count; i++) {
        const PkEntry *e = &table->entries[i];
        if (e->dpi == dpi && strcmp(e->name, name) == 0) {
            *data = e->data;
            *length = e->length;
            return true;
        }
    }
    return false;
}

/* ---- pdfTeX's arithmetic ---- */

/* pdfTeX's divide_scaled: s/m rounded to dd decimal digits (as an integer), halves away from zero. */
static int64_t divide_scaled(int64_t s, int64_t m, int dd) {
    int sign = 1;
    if (s < 0) {
        sign = -sign;
        s = -s;
    }
    if (m < 0) {
        sign = -sign;
        m = -m;
    }
    if (m == 0) {
        return 0;
    }
    int64_t q = s / m;
    int64_t r = s % m;
    for (int i = 0; i < dd; i++) {
        q = 10 * q + (10 * r) / m;
        r = (10 * r) % m;
    }
    if (2 * r >= m) {
        q += 1;
    }
    return sign * q;
}

/* C's round of a double (halves away from zero). */
static int64_t round_half_away(double x) {
    if (x >= 0.0) {
        return (int64_t)(x + 0.5);
    }
    return -(int64_t)(-x + 0.5);
}

#define ONE_HUNDRED_BP_SP 6578176

/* get_pk_font_scale: the scale of the glyph space (one pixel), to five decimals */
static int64_t pk_font_scale(int64_t size_sp, long resolution, int digits) {
    int64_t factor = divide_scaled(72, resolution, 5 + digits);
    int64_t size_bp = divide_scaled(size_sp, ONE_HUNDRED_BP_SP, digits + 2);
    return divide_scaled(factor, size_bp, 0);
}

/* pk_char_width: the width in the glyph space, in hundredths */
static int64_t pk_char_width(int64_t w, int64_t size_sp, int64_t scale) {
    return divide_scaled(divide_scaled(w, size_sp, 7), scale, 0);
}

int64_t pk_char_advance_sp(int64_t w, int64_t size_sp, long resolution, int digits) {
    int64_t scale = pk_font_scale(size_sp, resolution, digits);
    if (scale == 0) {
        return 0;
    }
    int64_t width = pk_char_width(w, size_sp, scale);
    double advance = ((double)scale / 100000.0) * ((double)width / 100.0) * (double)size_sp;
    return (int64_t)advance;            /* (C's conversion of pdfTeX's double to scaled: toward zero) */
}

/* pdf_print_real: m/10^d, without trailing zeros */
static void put_real(StrBuf *b, int64_t m, int d) {
    static const int64_t ten[10] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
    if (m < 0) {
        strbuf_append(b, '-');
        m = -m;
    }
    strbuf_printf(b, "%lld", (long long)(m / ten[d]));
    m = m % ten[d];
    if (m > 0) {
        strbuf_append(b, '.');
        d -= 1;
        while (m < ten[d]) {
            strbuf_append(b, '0');
            d -= 1;
        }
        while (m % 10 == 0) {
            m /= 10;
        }
        strbuf_printf(b, "%lld", (long long)m);
    }
}

/* ---- the PK file ---- */

typedef struct {
    int code;
    int32_t w, h, hoff, voff;
    uint8_t *bits;              /* h rows of (w + 7) / 8 bytes, the leftmost pixel in the high bit */
} PkGlyph;

typedef struct {
    const uint8_t *p;
    size_t length;
    size_t pos;
    size_t end;                 /* the end of the packet being read */
    bool bad;
} PkReader;

static uint32_t pk_unsigned(PkReader *r, int bytes) {
    uint32_t v = 0;
    for (int i = 0; i < bytes; i++) {
        if (r->pos >= r->end) {
            r->bad = true;
            return 0;
        }
        v = (v << 8) | r->p[r->pos];
        r->pos += 1;
    }
    return v;
}

static int32_t pk_signed(PkReader *r, int bytes) {
    uint32_t v = pk_unsigned(r, bytes);
    int bits = 8 * bytes;
    if (bits < 32 && (v & (1u << (bits - 1))) != 0) {
        return (int32_t)v - (int32_t)(1u << bits);
    }
    return (int32_t)v;
}

typedef struct {
    PkReader *r;
    int half;                   /* the low nybble of `byte` is next when 1 */
    uint8_t byte;
    int dyn_f;
    long repeat;
} Nybbles;

static int nybble(Nybbles *n) {
    if (n->half == 1) {
        n->half = 0;
        return n->byte & 15;
    }
    n->byte = (uint8_t)pk_unsigned(n->r, 1);
    n->half = 1;
    return n->byte >> 4;
}

/* pkin.c's pkpackednum, without its recursion: a run count, and a repeat count of the row when the number says so */
static long packed_number(Nybbles *n) {
    for (int depth = 0; depth < 3 && !n->r->bad; depth++) {
        int i = nybble(n);
        if (i == 0) {
            int j = 0;
            do {
                j = nybble(n);
                i += 1;
            } while (j == 0 && i < 8 && !n->r->bad);
            if (j == 0) {
                n->r->bad = true;
                return 0;
            }
            long v = j;
            while (i > 0) {
                v = v * 16 + nybble(n);
                i -= 1;
            }
            return v - 15 + (13 - n->dyn_f) * 16 + n->dyn_f;
        }
        if (i <= n->dyn_f) {
            return i;
        }
        if (i < 14) {
            return (i - n->dyn_f - 1) * 16 + nybble(n) + n->dyn_f + 1;
        }
        if (depth > 0) {
            n->r->bad = true;               /* a second repeat count for the row */
            return 0;
        }
        if (i == 14) {
            /* (the count that follows a 14 is an ordinary number) */
            n->repeat = packed_number(n);
        } else {
            n->repeat = 1;
        }
    }
    n->r->bad = true;
    return 0;
}

static void set_bits(uint8_t *row, int32_t from, int32_t count) {
    for (int32_t x = from; x < from + count; x++) {
        row[x / 8] = (uint8_t)(row[x / 8] | (0x80u >> (x % 8)));
    }
}

/* The raster of glyph g (w, h at least 1), from the packet at r->pos. */
static bool pk_raster(PkReader *r, int dyn_f, bool black, PkGlyph *g) {
    size_t row_bytes = ((size_t)g->w + 7) / 8;
    g->bits = xcalloc((size_t)g->h * row_bytes + 1, 1);
    if (dyn_f == 14) {
        /* a bitmap, row after row with no padding */
        size_t bit = 0;
        uint8_t byte = 0;
        for (int32_t y = 0; y < g->h; y++) {
            for (int32_t x = 0; x < g->w; x++) {
                if (bit % 8 == 0) {
                    byte = (uint8_t)pk_unsigned(r, 1);
                }
                if ((byte & (0x80u >> (bit % 8))) != 0) {
                    set_bits(g->bits + (size_t)y * row_bytes, x, 1);
                }
                bit += 1;
            }
        }
        return !r->bad;
    }
    Nybbles n;
    n.r = r;
    n.half = 0;
    n.byte = 0;
    n.dyn_f = dyn_f;
    n.repeat = 0;
    uint8_t *row = xcalloc(row_bytes + 1, 1);
    int32_t x = 0;
    int32_t y = 0;
    while (y < g->h && !r->bad) {
        long count = packed_number(&n);
        if (count < 0) {
            r->bad = true;
            break;
        }
        while (count > 0 && !r->bad) {
            if (y >= g->h) {
                r->bad = true;              /* more bits than the glyph has */
                break;
            }
            long room = g->w - x;
            long take = count;
            if (take > room) {
                take = room;
            }
            if (black) {
                set_bits(row, x, (int32_t)take);
            }
            x += (int32_t)take;
            count -= take;
            if (x == g->w) {
                long copies = 1 + n.repeat;
                n.repeat = 0;
                for (long k = 0; k < copies; k++) {
                    if (y >= g->h) {
                        r->bad = true;
                        break;
                    }
                    memcpy(g->bits + (size_t)y * row_bytes, row, row_bytes);
                    y += 1;
                }
                memset(row, 0, row_bytes);
                x = 0;
            }
        }
        black = !black;
    }
    free(row);
    if (x != 0) {
        r->bad = true;
    }
    return !r->bad;
}

static void glyphs_free(PkGlyph *glyphs, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(glyphs[i].bits);
    }
    free(glyphs);
}

/* The glyphs of a PK file whose codes are in `wanted`, in the order of the file (pdfTeX's readchar). */
static bool pk_glyphs(const uint8_t *p, size_t length, const uint8_t wanted[32], PkGlyph **out, size_t *out_count, char *error,
                      size_t error_size) {
    *out = NULL;
    *out_count = 0;
    PkReader r = {p, length, 0, length, false};
    if (pk_unsigned(&r, 1) != 247 || pk_unsigned(&r, 1) != 89) {
        snprintf(error, error_size, "not a PK file");
        return false;
    }
    uint32_t comment = pk_unsigned(&r, 1);
    if (r.pos + comment + 16 > length) {
        snprintf(error, error_size, "a PK file ends in its preamble");
        return false;
    }
    r.pos += comment + 16;
    PkGlyph *glyphs = xcalloc(257, sizeof *glyphs);
    size_t count = 0;
    for (;;) {
        r.end = length;
        uint32_t flag = pk_unsigned(&r, 1);
        if (r.bad) {
            snprintf(error, error_size, "a PK file ends without its postamble");
            glyphs_free(glyphs, count);
            return false;
        }
        if (flag >= 240) {
            if (flag <= 243) {
                uint32_t skip = pk_unsigned(&r, (int)flag - 239);
                if (r.bad || skip > length - r.pos) {
                    snprintf(error, error_size, "a special of a PK file runs past its end");
                    glyphs_free(glyphs, count);
                    return false;
                }
                r.pos += skip;
                continue;
            }
            if (flag == 244) {
                (void)pk_unsigned(&r, 4);
                continue;
            }
            if (flag == 245) {
                break;
            }
            if (flag == 246) {
                continue;
            }
            snprintf(error, error_size, "a PK file has the unknown command %u", (unsigned)flag);
            glyphs_free(glyphs, count);
            return false;
        }
        int dyn_f = (int)(flag >> 4);
        bool black = (flag & 8) != 0;
        uint32_t packet = 0;
        uint32_t code = 0;
        PkGlyph g;
        memset(&g, 0, sizeof g);
        if ((flag & 7) == 7) {
            packet = pk_unsigned(&r, 4);
            code = pk_unsigned(&r, 4);
        } else if ((flag & 4) != 0) {
            packet = ((flag & 3) << 16) + pk_unsigned(&r, 2);
            code = pk_unsigned(&r, 1);
        } else {
            packet = ((flag & 3) << 8) + pk_unsigned(&r, 1);
            code = pk_unsigned(&r, 1);
        }
        if (r.bad || packet > length - r.pos) {
            snprintf(error, error_size, "a character of a PK file runs past its end");
            glyphs_free(glyphs, count);
            return false;
        }
        r.end = r.pos + packet;
        size_t next = r.end;
        if ((flag & 7) == 7) {
            (void)pk_unsigned(&r, 4);       /* tfm */
            (void)pk_unsigned(&r, 4);       /* dx */
            (void)pk_unsigned(&r, 4);       /* dy */
            g.w = pk_signed(&r, 4);
            g.h = pk_signed(&r, 4);
            g.hoff = pk_signed(&r, 4);
            g.voff = pk_signed(&r, 4);
        } else if ((flag & 4) != 0) {
            (void)pk_unsigned(&r, 3);
            (void)pk_unsigned(&r, 2);
            g.w = (int32_t)pk_unsigned(&r, 2);
            g.h = (int32_t)pk_unsigned(&r, 2);
            g.hoff = pk_signed(&r, 2);
            g.voff = pk_signed(&r, 2);
        } else {
            (void)pk_unsigned(&r, 3);
            (void)pk_unsigned(&r, 1);
            g.w = (int32_t)pk_unsigned(&r, 1);
            g.h = (int32_t)pk_unsigned(&r, 1);
            g.hoff = pk_signed(&r, 1);
            g.voff = pk_signed(&r, 1);
        }
        if (r.bad || g.w < 0 || g.h < 0 || g.w > PK_SIDE_MAX || g.h > PK_SIDE_MAX || (int64_t)g.w * g.h > PK_BITS_MAX ||
            dyn_f > 14) {
            snprintf(error, error_size, "a character of a PK file is malformed");
            glyphs_free(glyphs, count);
            return false;
        }
        g.code = (int)code;
        bool want = code < 256 && (wanted[code / 8] & (1u << (code % 8))) != 0 && count < 256;
        if (want && g.w > 0 && g.h > 0) {
            if (!pk_raster(&r, dyn_f, black, &g)) {
                free(g.bits);
                snprintf(error, error_size, "the raster of character %u of a PK file is malformed", (unsigned)code);
                glyphs_free(glyphs, count);
                return false;
            }
        }
        if (want) {
            glyphs[count] = g;
            count += 1;
        }
        r.pos = next;
    }
    *out = glyphs;
    *out_count = count;
    return true;
}

/* ---- the Type 3 font ---- */

bool pk_type3_objects(const PkType3 *font, size_t *objects, char *error, size_t error_size) {
    PkGlyph *glyphs = NULL;
    size_t count = 0;
    if (!pk_glyphs(font->pk, font->pk_length, font->chars, &glyphs, &count, error, error_size)) {
        return false;
    }
    glyphs_free(glyphs, count);
    *objects = 4 + count;
    return true;
}

static void stream_object(StrBuf *out, size_t number, const StrBuf *data, int level) {
    strbuf_printf(out, "%zu 0 obj\n", number);
    if (level > 0 && data->length > 0) {
        uLongf packed_length = compressBound((uLong)data->length);
        uint8_t *packed = xmalloc((size_t)packed_length + 1);
        if (compress2(packed, &packed_length, data->data, (uLong)data->length, level) == Z_OK) {
            strbuf_printf(out, "<<\n/Length %lu\n/Filter /FlateDecode\n>>\nstream\n", (unsigned long)packed_length);
            strbuf_append_bytes(out, packed, (size_t)packed_length);
            free(packed);
            strbuf_append_bytes(out, (const uint8_t *)"\nendstream\nendobj\n", 18);
            return;
        }
        free(packed);
        /* (zlib failing is out of memory: the stream is written as it is, which a reader takes the same) */
    }
    strbuf_printf(out, "<<\n/Length %zu\n>>\nstream\n", data->length);
    strbuf_append_bytes(out, data->data, data->length);
    strbuf_append_bytes(out, (const uint8_t *)"\nendstream\nendobj\n", 18);
}

static bool char_marked(const uint8_t chars[32], int c) {
    return (chars[c / 8] & (1u << (c % 8))) != 0;
}

bool pk_type3_write(const PkType3 *font, StrBuf *out, size_t *offsets, char *error, size_t error_size) {
    PkGlyph *glyphs = NULL;
    size_t count = 0;
    if (!pk_glyphs(font->pk, font->pk_length, font->chars, &glyphs, &count, error, error_size)) {
        return false;
    }
    size_t base = out->length;
    int64_t scale = pk_font_scale(font->size_sp, font->resolution, font->digits);
    if (scale == 0) {
        glyphs_free(glyphs, count);
        snprintf(error, error_size, "a bitmap font of size 0");
        return false;
    }
    int64_t widths[256];
    size_t procs[256];
    memset(widths, 0, sizeof widths);
    memset(procs, 0, sizeof procs);
    int64_t bbox[4] = {0, 0, 0, 0};
    StrBuf glyph_objects = {0};
    size_t glyph_offsets[257];
    for (size_t i = 0; i < count; i++) {
        PkGlyph *g = &glyphs[i];
        int c = g->code;
        widths[c] = pk_char_width(font->width_sp[c], font->size_sp, scale);
        int64_t cw = g->w;
        int64_t ch = g->h;
        int64_t xoff = g->hoff;
        int64_t yoff = g->voff;
        bool null_glyph = false;
        if (cw < 1 || ch < 1) {
            cw = round_half_away((double)widths[c] / 100.0);
            ch = 1;
            xoff = 0;
            yoff = 0;
            null_glyph = true;
        }
        int64_t llx = -xoff;
        int64_t lly = yoff - ch + 1;
        int64_t urx = cw + llx + 1;
        int64_t ury = ch + lly;
        if (i == 0) {
            bbox[0] = llx;
            bbox[1] = lly;
            bbox[2] = urx;
            bbox[3] = ury;
        } else {
            if (llx < bbox[0]) {
                bbox[0] = llx;
            }
            if (lly < bbox[1]) {
                bbox[1] = lly;
            }
            if (urx > bbox[2]) {
                bbox[2] = urx;
            }
            if (ury > bbox[3]) {
                bbox[3] = ury;
            }
        }
        size_t number = font->first_object + 4 + i;
        procs[c] = number;
        StrBuf proc = {0};
        put_real(&proc, widths[c], 2);
        strbuf_printf(&proc, " 0 %lld %lld %lld %lld d1\n", (long long)llx, (long long)lly, (long long)urx, (long long)ury);
        if (!null_glyph) {
            strbuf_printf(&proc, "q\n%lld 0 0 %lld %lld %lld cm\nBI\n", (long long)cw, (long long)ch, (long long)llx, (long long)lly);
            strbuf_printf(&proc, "/W %lld\n/H %lld\n", (long long)cw, (long long)ch);
            const char *head = "/IM true\n/BPC 1\n/D [1 0]\nID ";
            strbuf_append_bytes(&proc, (const uint8_t *)head, strlen(head));
            size_t row_bytes = ((size_t)cw + 7) / 8;
            strbuf_append_bytes(&proc, g->bits, row_bytes * (size_t)ch);
            const char *tail = "\nEI\nQ\n";
            strbuf_append_bytes(&proc, (const uint8_t *)tail, strlen(tail));
        }
        glyph_offsets[i] = glyph_objects.length;
        stream_object(&glyph_objects, number, &proc, font->level);
        strbuf_free(&proc);
    }
    int first_char = font->bc;
    while (first_char <= font->ec && !char_marked(font->chars, first_char)) {
        first_char += 1;
    }
    int last_char = font->ec;
    while (last_char > first_char && !char_marked(font->chars, last_char)) {
        last_char -= 1;
    }
    if (first_char > font->ec) {
        first_char = font->ec;
        last_char = font->ec;
    }
    size_t widths_obj = font->first_object + 1;
    size_t encoding_obj = font->first_object + 2;
    size_t procs_obj = font->first_object + 3;
    offsets[0] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n<<\n/Type /Font\n/Subtype /Type3\n/Name /F%ld\n", font->first_object, font->name_number);
    if (font->attr_length > 0) {
        strbuf_append_bytes(out, font->attr, font->attr_length);
        strbuf_append(out, '\n');
    }
    strbuf_printf(out, "/FontMatrix [");
    put_real(out, scale, 5);
    strbuf_printf(out, " 0 0 ");
    put_real(out, scale, 5);
    strbuf_printf(out, " 0 0]\n/FontBBox [ %lld %lld %lld %lld ]\n", (long long)bbox[0], (long long)bbox[1], (long long)bbox[2],
                  (long long)bbox[3]);
    strbuf_printf(out, "/Resources << /ProcSet [ /PDF /ImageB ] >>\n/FirstChar %d\n/LastChar %d\n", first_char, last_char);
    strbuf_printf(out, "/Widths %zu 0 R\n/Encoding %zu 0 R\n/CharProcs %zu 0 R\n>>\nendobj\n", widths_obj, encoding_obj, procs_obj);
    offsets[1] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n[", widths_obj);
    for (int c = first_char; c <= last_char; c++) {
        put_real(out, widths[c], 2);
        strbuf_append(out, ' ');
    }
    strbuf_printf(out, "]\nendobj\n");
    offsets[2] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n<<\n/Type /Encoding\n/Differences [%d", encoding_obj, first_char);
    bool notdef = false;
    if (procs[first_char] == 0) {
        strbuf_printf(out, "/.notdef");
        notdef = true;
    } else {
        strbuf_printf(out, "/a%d", first_char);
    }
    for (int c = first_char + 1; c <= last_char; c++) {
        if (procs[c] == 0) {
            if (!notdef) {
                strbuf_printf(out, " %d/.notdef", c);
                notdef = true;
            }
        } else {
            if (notdef) {
                strbuf_printf(out, " %d", c);
                notdef = false;
            }
            strbuf_printf(out, "/a%d", c);
        }
    }
    strbuf_printf(out, "]\n>>\nendobj\n");
    offsets[3] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n<<\n", procs_obj);
    for (int c = first_char; c <= last_char; c++) {
        if (procs[c] != 0) {
            strbuf_printf(out, "/a%d %zu 0 R\n", c, procs[c]);
        }
    }
    strbuf_printf(out, ">>\nendobj\n");
    size_t glyphs_at = out->length - base;
    strbuf_append_bytes(out, glyph_objects.data, glyph_objects.length);
    for (size_t i = 0; i < count; i++) {
        offsets[4 + i] = glyphs_at + glyph_offsets[i];
    }
    strbuf_free(&glyph_objects);
    glyphs_free(glyphs, count);
    return true;
}
