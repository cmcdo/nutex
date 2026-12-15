/* Glyph pages for a `nutex serve` client (glyphs.h).
 *
 * A page that the client shows and that changed (pdfout.c, view_shipped) is written, when the client asked for glyphs, as a list of
 * what its content stream draws: glyphs at the positions the PDF writer gives them (pdf_page_places: the viewer's pen, after
 * pdfTeX's rounding of 5.73), rules, and fill colours set by literals that only set a plain colour. A page with anything else that
 * draws (a literal that is not a plain colour, \pdfsetmatrix, a form, an image, a page attribute that rotates or crops it, a font
 * that is not a Type 1 font whose outlines can be read) is not written: the caller sends its PDF instead. The byte layouts are in
 * docs/nutex.md ("Glyph pages") and are what a client decodes; tools/glyph_format.py reads them for the tests.
 *
 * Fonts. Each font a page uses is written once per process as STEM.font-F.bin: the outline of every glyph its 256 codes name, run
 * from the Type 1 charstrings (t1outline.c), with the font matrix the PDF writer gives it (SlantFont, ExtendFont). F is given in
 * order of first use and stays for the life of the process; a font is "the same" when its file's bytes are the same (compared in
 * full), so a cold build inside the process (a new state) finds the ids it had. What a state's TFM names lead to is kept per state
 * and dropped with it (glyphs_state_gone).
 *
 * Output only: nothing here is read by the engine, and the document's files do not depend on it. It is listed with the pages a
 * client shows at the top of record.c. */
#define _POSIX_C_SOURCE 200809L
#include "glyphs.h"
#include "tex.h"
#include "font.h"
#include "t1outline.h"
#include "pagefiles.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    GLYPH_FONTS_MAX = 1024,         /* fonts announced by one process; a page with a font beyond these is sent as PDF */
    GLYPH_FACES_MAX = 0xFF00,       /* faces of one page (a slot's first field below this is a face) */
    GLYPH_COLOUR_DEPTH_MAX = 256,   /* \pdfsave nested on one page */
    GLYPH_PAGE_SLOTS_MAX = 1 << 24, /* slots of one page (192 MiB): a page beyond this is sent as PDF */
    GLYPH_LITERAL_NUMBERS_MAX = 8,  /* numbers before one operator of a colour literal */
    SLOT_RULE = 0xFF01,
    SLOT_COLOUR = 0xFF02,
    PAGE_HEADER_BYTES = 32,
    FACE_BYTES = 12,
    SLOT_BYTES = 12,
    FONT_HEADER_BYTES = 44,
    FONT_GLYPH_BYTES = 20,
    FORMAT_VERSION = 1
};

#define BP_PER_SP_GLYPHS (72.0 / 72.27 / 65536.0)

/* ---- little-endian bytes ---- */

static void put_u8(StrBuf *b, uint32_t v) {
    strbuf_reserve(b, 1);
    b->data[b->length] = (uint8_t)v;
    b->length += 1;
}

static void put_u16(StrBuf *b, uint32_t v) {
    strbuf_reserve(b, 2);
    b->data[b->length] = (uint8_t)(v & 0xFF);
    b->data[b->length + 1] = (uint8_t)((v >> 8) & 0xFF);
    b->length += 2;
}

static void put_u32(StrBuf *b, uint32_t v) {
    strbuf_reserve(b, 4);
    b->data[b->length] = (uint8_t)(v & 0xFF);
    b->data[b->length + 1] = (uint8_t)((v >> 8) & 0xFF);
    b->data[b->length + 2] = (uint8_t)((v >> 16) & 0xFF);
    b->data[b->length + 3] = (uint8_t)((v >> 24) & 0xFF);
    b->length += 4;
}

static void put_i32(StrBuf *b, int32_t v) {
    put_u32(b, (uint32_t)v);
}

static void put_f32(StrBuf *b, double v) {
    float f = (float)v;
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof bits);
    put_u32(b, bits);
}

static void put_text(StrBuf *b, const char *text) {
    size_t n = strlen(text);
    strbuf_reserve(b, n);
    memcpy(b->data + b->length, text, n);
    b->length += n;
}

static void flush_stdout(void) {
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
}

static bool debug_wanted(void) {
    const char *value = getenv("NUTEX_GLYPHS_DEBUG");
    if (value == NULL) {
        return false;
    }
    if (value[0] == 0) {
        return false;
    }
    return strcmp(value, "0") != 0;
}

/* ---- fonts ---- */

typedef struct {
    uint8_t *bytes;                 /* the font file */
    size_t length;
    char key[33];                   /* the MD5 of the bytes, in hex: the client's cache key */
    char *path;
} SentFont;

static SentFont g_fonts[GLYPH_FONTS_MAX];
static size_t g_font_count;

/* What a state's TFM names lead to: a font id, or 0 when the font cannot be drawn from outlines (its pages go as PDF). */
typedef struct {
    char *tfm;
    int id;
} StateFont;

static const struct TexState *g_fonts_state;
static StateFont *g_state_fonts;
static size_t g_state_font_count, g_state_font_cap;

static void state_fonts_forget(void) {
    for (size_t i = 0; i < g_state_font_count; ++i) {
        free(g_state_fonts[i].tfm);
    }
    free(g_state_fonts);
    g_state_fonts = NULL;
    g_state_font_count = 0;
    g_state_font_cap = 0;
    g_fonts_state = NULL;
}

void glyphs_state_gone(const struct TexState *s) {
    if (g_fonts_state == s) {
        state_fonts_forget();
    }
}

/* The font file of `src` (byte layout in docs/nutex.md). False with the reason in `error`. */
static bool font_file_make(const PdfOutlineSource *src, StrBuf *out, char *error, size_t error_cap) {
    T1Program program;
    if (!t1_program_read(src->program, src->program_len, src->file_name, &program, error, error_cap)) {
        return false;
    }
    double matrix[6];
    for (int k = 0; k < 6; ++k) {
        matrix[k] = program.matrix[k];
    }
    if (src->slant != 0.0 || src->extend != 1.0) {
        /* as the writer rewrites /FontMatrix for SlantFont and ExtendFont (t1subset.c) */
        matrix[0] = 0.001 * src->extend;
        matrix[1] = 0.0;
        matrix[2] = 0.001 * src->slant;
        matrix[3] = 0.001;
        matrix[4] = 0.0;
        matrix[5] = 0.0;
    }
    T1Path path;
    memset(&path, 0, sizeof path);
    int codes[256];
    double advances[256];
    size_t first_cmd[256];
    size_t ncmds[256];
    size_t first_coord[256];
    int count = 0;
    bool ok = true;
    for (int code = 0; code < 256 && ok; ++code) {
        const char *name = src->names[code];
        if (name == NULL) {
            continue;
        }
        const T1Charstring *cs = t1_program_glyph(&program, name);
        if (cs == NULL) {
            continue;                   /* the PDF shows nothing for a glyph the font does not have */
        }
        size_t cmds_before = path.ncmds;
        size_t coords_before = path.ncoords;
        double advance = 0.0;
        if (!t1_glyph_outline(&program, cs, src->file_name, &path, &advance, error, error_cap)) {
            ok = false;
            break;
        }
        codes[count] = code;
        advances[count] = advance;
        first_cmd[count] = cmds_before;
        ncmds[count] = path.ncmds - cmds_before;
        first_coord[count] = coords_before;
        count += 1;
    }
    t1_program_free(&program);
    if (!ok) {
        t1_path_free(&path);
        return false;
    }
    if (path.ncmds > UINT32_MAX || path.ncoords > UINT32_MAX) {
        t1_path_free(&path);
        snprintf(error, error_cap, "font file %s: its outlines are too large", src->file_name);
        return false;
    }
    put_text(out, "NUGF");
    put_u32(out, FORMAT_VERSION);
    put_u32(out, (uint32_t)count);
    put_u32(out, (uint32_t)path.ncmds);
    put_u32(out, (uint32_t)path.ncoords);
    for (int k = 0; k < 6; ++k) {
        put_f32(out, matrix[k]);
    }
    for (int i = 0; i < count; ++i) {
        put_u16(out, (uint32_t)codes[i]);
        put_u16(out, 0);
        put_f32(out, advances[i]);
        put_u32(out, (uint32_t)first_cmd[i]);
        put_u32(out, (uint32_t)ncmds[i]);
        put_u32(out, (uint32_t)first_coord[i]);
    }
    for (size_t i = 0; i < path.ncoords; ++i) {
        put_f32(out, (double)path.coords[i]);
    }
    for (size_t i = 0; i < path.ncmds; ++i) {
        put_u8(out, path.cmds[i]);
    }
    t1_path_free(&path);
    return true;
}

static void announce(const SentFont *f, size_t index) {
    printf("font id=%zu key=%s file=%s\n", index + 1, f->key, f->path);
}

/* The id of the font with these bytes: an announced one, or a new one written and announced now. 0 when it cannot be. */
static int font_id_of_bytes(StrBuf *bytes, const char *stem) {
    for (size_t i = 0; i < g_font_count; ++i) {
        if (g_fonts[i].length == bytes->length && memcmp(g_fonts[i].bytes, bytes->data, bytes->length) == 0) {
            free(bytes->data);
            memset(bytes, 0, sizeof *bytes);
            return (int)i + 1;
        }
    }
    if (g_font_count >= GLYPH_FONTS_MAX) {
        fprintf(stderr, "NuTeX: glyph pages: more than %d fonts; pages with more are sent as PDF\n", GLYPH_FONTS_MAX);
        free(bytes->data);
        memset(bytes, 0, sizeof *bytes);
        return 0;
    }
    SentFont *f = &g_fonts[g_font_count];
    size_t cap = strlen(stem) + 32;
    f->path = xmalloc(cap);
    snprintf(f->path, cap, "%s.font-%zu.bin", stem, g_font_count + 1);
    if (!file_write_or_say(f->path, bytes->data, bytes->length)) {
        free(f->path);
        f->path = NULL;
        free(bytes->data);
        memset(bytes, 0, sizeof *bytes);
        return -1;
    }
    pagefiles_written(f->path);     /* (recorded before the client is told: removed when no server serves it) */
    uint8_t digest[16];
    tex_md5(bytes->data, bytes->length, digest);
    for (int k = 0; k < 16; ++k) {
        snprintf(f->key + 2 * k, 3, "%02x", digest[k]);
    }
    f->bytes = bytes->data;
    f->length = bytes->length;
    memset(bytes, 0, sizeof *bytes);
    g_font_count += 1;
    announce(f, g_font_count - 1);
    return (int)g_font_count;
}

/* The font id of font `root` of s (a font as the writer writes it): 0 when its outlines cannot be drawn, -1 when its file could
 * not be written. */
static int font_id(struct TexState *s, long root, const char *stem) {
    if (g_fonts_state != s) {
        state_fonts_forget();
        g_fonts_state = s;
    }
    const char *tfm = font_of(s, root)->name;
    for (size_t i = 0; i < g_state_font_count; ++i) {
        if (strcmp(g_state_fonts[i].tfm, tfm) == 0) {
            return g_state_fonts[i].id;
        }
    }
    int id = 0;
    PdfOutlineSource src;
    char error[T1_ERROR_MAX];
    if (!pdf_font_outline_source(s, root, &src)) {
        const char *why = "no outlines";
        if (src.why != NULL) {
            why = src.why;
        }
        fprintf(stderr, "NuTeX: glyph pages: font %s cannot be drawn (%s); its pages are sent as PDF\n", tfm, why);
    } else {
        StrBuf bytes = {0};
        double started_ms = now_ms();
        bool made = font_file_make(&src, &bytes, error, sizeof error);
        if (made && debug_wanted()) {
            fprintf(stderr, "NuTeX: glyph font %s: %zu bytes, %.3f ms\n", tfm, bytes.length, now_ms() - started_ms);
        }
        if (!made) {
            fprintf(stderr, "NuTeX: glyph pages: %s; the pages of font %s are sent as PDF\n", error, tfm);
            free(bytes.data);
        } else {
            id = font_id_of_bytes(&bytes, stem);
            if (id < 0) {
                return -1;              /* (not remembered: the next page tries again) */
            }
        }
    }
    if (g_state_font_count == g_state_font_cap) {
        size_t wanted = g_state_font_cap * 2;
        if (wanted == 0) {
            wanted = 16;
        }
        g_state_fonts = xrealloc(g_state_fonts, wanted * sizeof *g_state_fonts);
        g_state_font_cap = wanted;
    }
    size_t length = strlen(tfm);
    char *copy = xmalloc(length + 1);
    memcpy(copy, tfm, length + 1);
    g_state_fonts[g_state_font_count].tfm = copy;
    g_state_fonts[g_state_font_count].id = id;
    g_state_font_count += 1;
    return id;
}

void glyphs_fonts_again(void) {
    for (size_t i = 0; i < g_font_count; ++i) {
        announce(&g_fonts[i], i);
    }
    printf("fonts count=%zu\n", g_font_count);
    flush_stdout();
}

void glyphs_close(void) {
    for (size_t i = 0; i < g_font_count; ++i) {
        free(g_fonts[i].path);
        free(g_fonts[i].bytes);
        memset(&g_fonts[i], 0, sizeof g_fonts[i]);
    }
    g_font_count = 0;
    state_fonts_forget();
}

/* ---- colours ---- */

typedef struct {
    int space;                      /* 1 gray, 3 RGB, 4 CMYK */
    double c[4];
} Colour;

static bool colour_same(const Colour *a, const Colour *b) {
    if (a->space != b->space) {
        return false;
    }
    for (int k = 0; k < a->space; ++k) {
        if (a->c[k] != b->c[k]) {
            return false;
        }
    }
    return true;
}

static bool is_number_start(uint8_t c) {
    if (c >= '0' && c <= '9') {
        return true;
    }
    return c == '-' || c == '+' || c == '.';
}

static bool is_space(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0;
}

/* A literal that only sets colours: numbers and the operators g, rg, k (fill) and G, RG, K (stroke, which nothing here draws),
 * each with exactly its count of numbers. Sets *fill to the last fill colour it sets (left alone when it sets none). False for
 * anything else. */
static bool colour_literal(const uint8_t *text, size_t length, Colour *fill) {
    double numbers[GLYPH_LITERAL_NUMBERS_MAX];
    int count = 0;
    size_t i = 0;
    while (i < length) {
        if (is_space(text[i])) {
            i += 1;
            continue;
        }
        size_t start = i;
        while (i < length && !is_space(text[i])) {
            i += 1;
        }
        size_t word_length = i - start;
        char word[32];
        if (word_length >= sizeof word) {
            return false;
        }
        memcpy(word, text + start, word_length);
        word[word_length] = 0;
        if (is_number_start((uint8_t)word[0])) {
            char *end = NULL;
            double value = strtod(word, &end);
            if (end == NULL || *end != 0) {
                return false;
            }
            if (count >= GLYPH_LITERAL_NUMBERS_MAX) {
                return false;
            }
            numbers[count] = value;
            count += 1;
            continue;
        }
        int wanted = 0;
        bool is_fill = false;
        if (strcmp(word, "g") == 0) {
            wanted = 1;
            is_fill = true;
        } else if (strcmp(word, "rg") == 0) {
            wanted = 3;
            is_fill = true;
        } else if (strcmp(word, "k") == 0) {
            wanted = 4;
            is_fill = true;
        } else if (strcmp(word, "G") == 0) {
            wanted = 1;
        } else if (strcmp(word, "RG") == 0) {
            wanted = 3;
        } else if (strcmp(word, "K") == 0) {
            wanted = 4;
        } else {
            return false;
        }
        if (count != wanted) {
            return false;
        }
        if (is_fill) {
            fill->space = wanted;
            for (int k = 0; k < 4; ++k) {
                fill->c[k] = 0.0;
            }
            for (int k = 0; k < wanted; ++k) {
                fill->c[k] = numbers[k];
            }
        }
        count = 0;
    }
    return count == 0;
}

static uint32_t channel_byte(double v) {
    double clamped = v;
    if (clamped < 0.0) {
        clamped = 0.0;
    }
    if (clamped > 1.0) {
        clamped = 1.0;
    }
    return (uint32_t)floor(clamped * 255.0 + 0.5);
}

/* The colour as 8-bit sRGB, 0xRRGGBB: gray as three equal channels, CMYK by the formula of the PDF reference (10.3.5),
 * R = 1 - min(1, C + K) and so on. */
static uint32_t colour_rgb(const Colour *c) {
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    switch (c->space) {
    case 1:
        r = c->c[0];
        g = c->c[0];
        b = c->c[0];
        break;
    case 3:
        r = c->c[0];
        g = c->c[1];
        b = c->c[2];
        break;
    case 4:
        r = 1.0 - fmin(1.0, c->c[0] + c->c[3]);
        g = 1.0 - fmin(1.0, c->c[1] + c->c[3]);
        b = 1.0 - fmin(1.0, c->c[2] + c->c[3]);
        break;
    default:
        break;                      /* (no other space is made: colour_literal sets 1, 3 or 4) */
    }
    return channel_byte(r) << 16 | channel_byte(g) << 8 | channel_byte(b);
}

/* ---- pages ---- */

typedef struct {
    int id;
    int32_t size_sp;
    int32_t hscale;
} Face;

typedef struct {
    struct TexState *s;
    const struct PdfItem *page;
    int *font_ids;                  /* by font number (font_root of a glyph's font): the font id, after the scan */
    Face *faces;
    size_t nfaces, faces_cap;
    size_t last_face;
    StrBuf slots;
    size_t nslots, nglyphs;
    int64_t height_sp;              /* the /MediaBox height as written */
    int digits;
    Colour fill;                    /* the fill colour in force after the operations before `cursor` */
    Colour sent;                    /* the colour the slots have set */
    Colour saved[GLYPH_COLOUR_DEPTH_MAX];
    int depth;
    size_t cursor;
    bool failed;                    /* a limit was passed while placing: the page goes as PDF */
    char reason[160];
} PageBuild;

static void page_fail(PageBuild *b, const char *reason) {
    if (b->failed) {
        return;
    }
    b->failed = true;
    snprintf(b->reason, sizeof b->reason, "%s", reason);
}

/* Takes the colours of the operations before `op` into b->fill (the scan has checked them). */
static void colours_up_to(PageBuild *b, size_t op) {
    const struct PdfItem *page = b->page;
    while (b->cursor < op) {
        const POp *o = PDF_OP(page, b->cursor);
        b->cursor += 1;
        switch (o->kind) {
        case PO_LITERAL:
            if (!colour_literal(page->text + o->off, o->len, &b->fill)) {
                page_fail(b, "a literal changed between the scan and the placing");
            }
            break;
        case PO_SAVE:
            if (b->depth >= GLYPH_COLOUR_DEPTH_MAX) {
                page_fail(b, "\\pdfsave nested too deep");
                break;
            }
            b->saved[b->depth] = b->fill;
            b->depth += 1;
            break;
        case PO_RESTORE:
            if (b->depth > 0) {             /* an unmatched \pdfrestore draws nothing, as in the writer */
                b->depth -= 1;
                b->fill = b->saved[b->depth];
            }
            break;
        case PO_CHAR:
        case PO_RULE:
        case PO_SETMATRIX:
        case PO_SPECIAL:
        case PO_REFOBJ:
        case PO_ANNOT:
        case PO_DEST:
        case PO_REFXFORM:
        case PO_REFXIMAGE:
            break;
        }
    }
}

static bool slot_room(PageBuild *b, size_t count) {
    if (b->nslots + count > GLYPH_PAGE_SLOTS_MAX) {
        page_fail(b, "too many glyphs and rules");
        return false;
    }
    return true;
}

static void colour_slot_if_changed(PageBuild *b) {
    if (colour_same(&b->fill, &b->sent)) {
        return;
    }
    if (!slot_room(b, 1)) {
        return;
    }
    uint32_t packed = 0;
    for (int k = 0; k < b->fill.space; ++k) {
        packed |= channel_byte(b->fill.c[k]) << (8 * k);
    }
    put_u16(&b->slots, SLOT_COLOUR);
    put_u16(&b->slots, (uint32_t)b->fill.space);
    put_u32(&b->slots, colour_rgb(&b->fill));
    put_u32(&b->slots, packed);
    b->nslots += 1;
    b->sent = b->fill;
}

static bool face_is(const PageBuild *b, size_t face, int id, int32_t size_sp, int32_t hscale) {
    if (face >= b->nfaces) {
        return false;
    }
    const Face *f = &b->faces[face];
    if (f->id != id) {
        return false;
    }
    if (f->size_sp != size_sp) {
        return false;
    }
    return f->hscale == hscale;
}

static bool in_i32(int64_t v) {
    return v >= INT32_MIN && v <= INT32_MAX;
}

static void place_glyph(void *arg, size_t op, long font, int code, int64_t x_sp, int64_t y_sp, int64_t size_sp, int ratio) {
    PageBuild *b = arg;
    if (b->failed) {
        return;
    }
    colours_up_to(b, op);
    colour_slot_if_changed(b);
    int id = b->font_ids[font];
    int64_t y_down_sp = b->height_sp - y_sp;
    if (!in_i32(x_sp) || !in_i32(y_down_sp) || !in_i32(size_sp)) {
        page_fail(b, "a glyph outside the range of the format");
        return;
    }
    int32_t hscale = 1000 + ratio;
    size_t face = b->last_face;
    if (!face_is(b, face, id, (int32_t)size_sp, hscale)) {
        face = 0;
        while (face < b->nfaces && !face_is(b, face, id, (int32_t)size_sp, hscale)) {
            face += 1;
        }
    }
    if (face == b->nfaces) {
        if (b->nfaces >= GLYPH_FACES_MAX) {
            page_fail(b, "too many faces");
            return;
        }
        if (b->nfaces == b->faces_cap) {
            size_t wanted = b->faces_cap * 2;
            if (wanted == 0) {
                wanted = 16;
            }
            b->faces = xrealloc(b->faces, wanted * sizeof *b->faces);
            b->faces_cap = wanted;
        }
        b->faces[face].id = id;
        b->faces[face].size_sp = (int32_t)size_sp;
        b->faces[face].hscale = hscale;
        b->nfaces += 1;
    }
    b->last_face = face;
    if (!slot_room(b, 1)) {
        return;
    }
    put_u16(&b->slots, (uint32_t)face);
    put_u16(&b->slots, (uint32_t)code);
    put_i32(&b->slots, (int32_t)x_sp);
    put_i32(&b->slots, (int32_t)y_down_sp);
    b->nslots += 1;
    b->nglyphs += 1;
}

/* A length in bp as the writer writes it (put_num at the page's digits), in sp. */
static int64_t written_sp(double v_bp, int digits) {
    double unit = 1.0;
    for (int i = 0; i < digits; ++i) {
        unit *= 10.0;
    }
    double rounded = floor(v_bp * unit + 0.5) / unit;
    return (int64_t)llround(rounded / BP_PER_SP_GLYPHS);
}

static void place_rule(void *arg, size_t op, double x_bp, double y_bp, double w_bp, double h_bp) {
    PageBuild *b = arg;
    if (b->failed) {
        return;
    }
    colours_up_to(b, op);
    colour_slot_if_changed(b);
    int64_t x_sp = written_sp(x_bp, b->digits);
    int64_t y_sp = written_sp(y_bp, b->digits);
    int64_t w_sp = written_sp(w_bp, b->digits);
    int64_t h_sp = written_sp(h_bp, b->digits);
    if (w_sp < 0) {
        x_sp += w_sp;
        w_sp = -w_sp;
    }
    if (h_sp < 0) {
        y_sp += h_sp;
        h_sp = -h_sp;
    }
    int64_t top_sp = b->height_sp - (y_sp + h_sp);
    if (!in_i32(x_sp) || !in_i32(top_sp) || !in_i32(w_sp) || !in_i32(h_sp)) {
        page_fail(b, "a rule outside the range of the format");
        return;
    }
    if (!slot_room(b, 2)) {
        return;
    }
    put_u16(&b->slots, SLOT_RULE);
    put_u16(&b->slots, 0);
    put_i32(&b->slots, (int32_t)x_sp);
    put_i32(&b->slots, (int32_t)top_sp);
    put_u32(&b->slots, 0);
    put_i32(&b->slots, (int32_t)w_sp);
    put_i32(&b->slots, (int32_t)h_sp);
    b->nslots += 2;
}

static bool attr_has(const struct PdfItem *page, const char *needle) {
    if (page->attr_len == 0) {
        return false;
    }
    size_t n = strlen(needle);
    const uint8_t *text = page->text + page->attr_off;
    for (size_t i = 0; i + n <= page->attr_len; ++i) {
        if (memcmp(text + i, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

/* What on the page the format cannot express, or NULL. Fonts are looked at afterwards. */
static const char *page_fallback_reason(const struct PdfItem *page) {
    if (attr_has(page, "/Rotate")) {
        return "\\pdfpageattr rotates the page";
    }
    if (attr_has(page, "Box")) {
        return "\\pdfpageattr sets a page box";
    }
    if (attr_has(page, "/UserUnit")) {
        return "\\pdfpageattr sets /UserUnit";
    }
    for (size_t k = 0; k < page->nops; ++k) {
        const POp *op = PDF_OP(page, k);
        switch (op->kind) {
        case PO_CHAR:
            if (op->code > 255) {
                return "a character code above 255";
            }
            break;
        case PO_LITERAL: {
            Colour scratch;
            memset(&scratch, 0, sizeof scratch);
            if (!colour_literal(page->text + op->off, op->len, &scratch)) {
                return "a literal that is not a plain colour (\\pdfliteral, \\special{pdf:...})";
            }
            break;
        }
        case PO_SETMATRIX:
            return "\\pdfsetmatrix";
        case PO_REFXFORM:
            return "a form (\\pdfrefxform)";
        case PO_REFXIMAGE:
            return "an image (\\pdfrefximage)";
        case PO_RULE:
        case PO_SAVE:
        case PO_RESTORE:
        case PO_SPECIAL:
        case PO_REFOBJ:
        case PO_ANNOT:
        case PO_DEST:
            break;
        }
    }
    return NULL;
}

static void say_fallback(long n, const char *reason) {
    if (debug_wanted()) {
        fprintf(stderr, "NuTeX: glyph page %ld: sent as PDF: %s\n", n, reason);
    }
}

GlyphsResult glyphs_page_send(struct TexState *s, const struct PdfItem *page, const char *stem, long n, char **path) {
    *path = NULL;
    double started_ms = now_ms();
    const char *reason = page_fallback_reason(page);
    if (reason != NULL) {
        say_fallback(n, reason);
        return GLYPHS_FALLBACK;
    }
    PageBuild b;
    memset(&b, 0, sizeof b);
    b.s = s;
    b.page = page;
    b.font_ids = xcalloc(s->nfonts + 1, sizeof *b.font_ids);
    for (size_t f = 0; f <= s->nfonts; ++f) {
        b.font_ids[f] = -2;             /* not looked at */
    }
    for (size_t k = 0; k < page->nops; ++k) {
        const POp *op = PDF_OP(page, k);
        if (op->kind != PO_CHAR) {
            continue;
        }
        if (op->font < 0 || (size_t)op->font >= s->nfonts) {
            free(b.font_ids);
            say_fallback(n, "a glyph of a font that is not loaded");
            return GLYPHS_FALLBACK;
        }
        long root = font_root(s, op->font);
        if (b.font_ids[root] != -2) {
            continue;
        }
        int id = font_id(s, root, stem);
        if (id < 0) {
            free(b.font_ids);
            return GLYPHS_FAILED;
        }
        if (id == 0) {
            free(b.font_ids);
            say_fallback(n, "a font whose outlines cannot be drawn");
            return GLYPHS_FALLBACK;
        }
        b.font_ids[root] = id;
    }
    b.height_sp = pdf_page_box_sp(page, page->height);
    int64_t width_sp = pdf_page_box_sp(page, page->width);
    b.digits = page->digits;
    if (b.digits < 0) {
        b.digits = 0;
    }
    if (b.digits > 4) {
        b.digits = 4;                   /* (as the writer's page_digits) */
    }
    b.fill.space = 1;
    b.sent.space = 1;
    PdfPlaceSink sink = { &b, place_glyph, place_rule };
    pdf_page_places(s, page, &sink);
    free(b.font_ids);
    if (!b.failed && (!in_i32(width_sp) || !in_i32(b.height_sp))) {
        page_fail(&b, "a page larger than the format holds");
    }
    if (b.failed) {
        say_fallback(n, b.reason);
        free(b.faces);
        free(b.slots.data);
        return GLYPHS_FALLBACK;
    }
    StrBuf file = {0};
    put_text(&file, "NUGP");
    put_u32(&file, FORMAT_VERSION);
    put_i32(&file, (int32_t)width_sp);
    put_i32(&file, (int32_t)b.height_sp);
    put_u32(&file, (uint32_t)b.nfaces);
    put_u32(&file, (uint32_t)b.nslots);
    put_u32(&file, (uint32_t)b.nglyphs);
    put_u32(&file, 0);
    for (size_t i = 0; i < b.nfaces; ++i) {
        put_u16(&file, (uint32_t)b.faces[i].id);
        put_u16(&file, 0);
        put_i32(&file, b.faces[i].size_sp);
        put_i32(&file, b.faces[i].hscale);
    }
    strbuf_reserve(&file, b.slots.length);
    if (b.slots.length > 0) {
        memcpy(file.data + file.length, b.slots.data, b.slots.length);
    }
    file.length += b.slots.length;
    free(b.faces);
    free(b.slots.data);
    size_t cap = strlen(stem) + 32;
    char *name = xmalloc(cap);
    snprintf(name, cap, "%s.glyphs-%ld.bin", stem, n);
    bool ok = file_write_or_say(name, file.data, file.length);
    free(file.data);
    if (!ok) {
        free(name);
        return GLYPHS_FAILED;
    }
    pagefiles_written(name);
    if (debug_wanted()) {
        fprintf(stderr, "NuTeX: glyph page %ld: %zu glyphs, %zu faces, %zu slots, %.3f ms\n", n, b.nglyphs, b.nfaces, b.nslots,
                now_ms() - started_ms);
    }
    *path = name;
    return GLYPHS_SENT;
}
