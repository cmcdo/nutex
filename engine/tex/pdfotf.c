#define _POSIX_C_SOURCE 200809L
/* The native fonts of a Unicode document in the PDF (pdfotf.h). */
#include "tex.h"
#include "font.h"
#include "otfont.h"
#include "pdfotf.h"

#include <hb.h>
#include <hb-ot.h>
#include <hb-subset.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static bool used_bit(const uint8_t *used, uint32_t gid) {
    return (used[gid / 8] & (1u << (gid % 8))) != 0;
}

static long width_tenths(hb_font_t *font, unsigned upem, uint32_t gid) {
    int64_t advance = hb_font_get_glyph_h_advance(font, gid);
    int64_t scaled = advance * 10000;
    int64_t tenths = 0;
    if (scaled >= 0) {
        tenths = (scaled * 2 + (int64_t)upem) / (2 * (int64_t)upem);
    } else {
        tenths = -((-scaled * 2 + (int64_t)upem) / (2 * (int64_t)upem));
    }
    return (long)tenths;
}

long otf_width_tenths(const Font *f, uint32_t gid) {
    return width_tenths(otfont_hb_font(f->ot), otfont_units(f->ot), gid);
}

/* a number of tenths written with one decimal, the decimal left out when it is zero */
static void put_tenths(StrBuf *b, long tenths) {
    if (tenths < 0) {
        strbuf_printf(b, "-");
        tenths = -tenths;
    }
    if (tenths % 10 == 0) {
        strbuf_printf(b, "%ld", tenths / 10);
        return;
    }
    strbuf_printf(b, "%ld.%ld", tenths / 10, tenths % 10);
}

static void stream_object(StrBuf *out, size_t number, const uint8_t *data, size_t length, int level, const char *extra) {
    strbuf_printf(out, "%zu 0 obj\n", number);
    if (level > 0 && length > 0) {
        uLongf packed_length = compressBound((uLong)length);
        uint8_t *packed = xmalloc((size_t)packed_length + 1);
        if (compress2(packed, &packed_length, data, (uLong)length, level) == Z_OK) {
            strbuf_printf(out, "<<\n/Length %lu\n/Filter /FlateDecode\n%s>>\nstream\n", (unsigned long)packed_length, extra);
            strbuf_append_bytes(out, packed, (size_t)packed_length);
            free(packed);
            strbuf_append_bytes(out, "\nendstream\nendobj\n", 18);
            return;
        }
        /* (zlib failing is out of memory: the stream is written as it is, which a reader takes the same) */
        free(packed);
    }
    strbuf_printf(out, "<<\n/Length %zu\n%s>>\nstream\n", length, extra);
    strbuf_append_bytes(out, data, length);
    strbuf_append_bytes(out, "\nendstream\nendobj\n", 18);
}

/* The PostScript name of the face (name 6), with only the characters a PDF name may have as they are; "NativeFont" when it has none */
static void ps_name(hb_face_t *face, char *out, size_t cap) {
    char raw[256];
    unsigned len = sizeof raw;
    unsigned got = hb_ot_name_get_utf8(face, HB_OT_NAME_ID_POSTSCRIPT_NAME, HB_LANGUAGE_INVALID, &len, raw);
    size_t m = 0;
    for (unsigned i = 0; i < got && i < len && m + 1 < cap; ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (c > 32 && c < 127 && strchr("()<>[]{}/%#", c) == NULL) {
            out[m] = (char)c;
            m += 1;
        }
    }
    out[m] = 0;
    if (m == 0) {
        snprintf(out, cap, "NativeFont");
    }
}

/* The subset tag: six capital letters made from the font's name and the glyphs shown (the same for the same font and glyphs) */
static void subset_tag(const char *name, const uint8_t *used, char tag[7]) {
    uint32_t h = 2166136261u;
    for (const char *p = name; *p != 0; ++p) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    for (size_t i = 0; i < OTF_GLYPH_BITS; ++i) {
        h = (h ^ used[i]) * 16777619u;
    }
    for (int i = 0; i < 6; ++i) {
        tag[i] = (char)('A' + h % 26);
        h /= 26;
        h = h * 2654435761u + 0x9E3779B9u;
    }
    tag[6] = 0;
}

static unsigned rd16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | p[1];
}

static int srd16(const uint8_t *p) {
    int v = (int)rd16(p);
    if (v >= 32768) {
        v -= 65536;
    }
    return v;
}

typedef struct {
    int bbox[4];
    int ascent, descent, cap_height;
    double italic_angle;
} Descriptor;

static int per_mille(int units, unsigned upem) {
    double v = (double)units * 1000.0 / (double)upem;
    if (v >= 0) {
        return (int)(v + 0.5);
    }
    return -(int)(-v + 0.5);
}

static void descriptor_of(hb_face_t *face, unsigned upem, Descriptor *d) {
    memset(d, 0, sizeof *d);
    unsigned length = 0;
    hb_blob_t *head = hb_face_reference_table(face, HB_TAG('h', 'e', 'a', 'd'));
    const uint8_t *data = (const uint8_t *)hb_blob_get_data(head, &length);
    if (data != NULL && length >= 54) {
        d->bbox[0] = per_mille(srd16(data + 36), upem);
        d->bbox[1] = per_mille(srd16(data + 38), upem);
        d->bbox[2] = per_mille(srd16(data + 40), upem);
        d->bbox[3] = per_mille(srd16(data + 42), upem);
    }
    hb_blob_destroy(head);
    hb_blob_t *hhea = hb_face_reference_table(face, HB_TAG('h', 'h', 'e', 'a'));
    data = (const uint8_t *)hb_blob_get_data(hhea, &length);
    if (data != NULL && length >= 36) {
        d->ascent = per_mille(srd16(data + 4), upem);
        d->descent = per_mille(srd16(data + 6), upem);
    }
    hb_blob_destroy(hhea);
    hb_blob_t *os2 = hb_face_reference_table(face, HB_TAG('O', 'S', '/', '2'));
    data = (const uint8_t *)hb_blob_get_data(os2, &length);
    d->cap_height = d->ascent;
    if (data != NULL && length >= 90 && rd16(data) >= 2) {
        d->cap_height = per_mille(srd16(data + 88), upem);
    }
    hb_blob_destroy(os2);
    hb_blob_t *post = hb_face_reference_table(face, HB_TAG('p', 'o', 's', 't'));
    data = (const uint8_t *)hb_blob_get_data(post, &length);
    if (data != NULL && length >= 8) {
        uint32_t fixed = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) | data[7];
        d->italic_angle = (double)(int32_t)fixed / 65536.0;
    }
    hb_blob_destroy(post);
}

/* ---- the text of glyphs ---- */

/* The characters of a glyph by its name (the Adobe Glyph List's rules for uniXXXX, uXXXX[XX] and single letters and digits, with
 * the components of a ligature name joined by '_' and a suffix after '.' left out); false when the name says nothing. */
static bool text_of_name(const char *name, uint32_t *out, size_t *n, size_t cap) {
    char base[128];
    size_t k = 0;
    while (name[k] != 0 && name[k] != '.' && k + 1 < sizeof base) {
        base[k] = name[k];
        k += 1;
    }
    base[k] = 0;
    if (k == 0) {
        return false;
    }
    *n = 0;
    char *saved = NULL;
    for (char *part = strtok_r(base, "_", &saved); part != NULL; part = strtok_r(NULL, "_", &saved)) {
        size_t len = strlen(part);
        if (len == 1 && ((part[0] >= 'a' && part[0] <= 'z') || (part[0] >= 'A' && part[0] <= 'Z'))) {
            if (*n >= cap) {
                return false;
            }
            out[*n] = (uint32_t)(unsigned char)part[0];
            *n += 1;
            continue;
        }
        if (len >= 7 && strncmp(part, "uni", 3) == 0 && (len - 3) % 4 == 0) {
            for (size_t at = 3; at < len; at += 4) {
                char hex[5];
                memcpy(hex, part + at, 4);
                hex[4] = 0;
                char *end = NULL;
                unsigned long v = strtoul(hex, &end, 16);
                if (end != hex + 4 || *n >= cap) {
                    return false;
                }
                out[*n] = (uint32_t)v;
                *n += 1;
            }
            continue;
        }
        if (len >= 5 && len <= 7 && part[0] == 'u') {
            char *end = NULL;
            unsigned long v = strtoul(part + 1, &end, 16);
            if (*end != 0 || v > 0x10FFFF || *n >= cap) {
                return false;
            }
            out[*n] = (uint32_t)v;
            *n += 1;
            continue;
        }
        return false;
    }
    return *n > 0;
}

static void put_utf16_hex(StrBuf *b, uint32_t c) {
    if (c >= 0x10000) {
        uint32_t v = c - 0x10000;
        strbuf_printf(b, "%04X%04X", (unsigned)(0xD800 + (v >> 10)), (unsigned)(0xDC00 + (v & 0x3FF)));
        return;
    }
    strbuf_printf(b, "%04X", (unsigned)c);
}

/* The ToUnicode CMap: each glyph shown that the cmap maps from a character (the least such character), else whose name tells
 * its characters */
static void tounicode(hb_face_t *face, hb_font_t *font, const uint8_t *used, uint32_t nglyphs, StrBuf *cmap) {
    uint32_t *first = xcalloc((size_t)nglyphs + 1, sizeof *first);
    hb_map_t *mapping = hb_map_create();
    hb_set_t *unicodes = hb_set_create();
    hb_face_collect_nominal_glyph_mapping(face, mapping, unicodes);
    hb_codepoint_t u = HB_SET_VALUE_INVALID;
    while (hb_set_next(unicodes, &u)) {
        hb_codepoint_t g = hb_map_get(mapping, u);
        if (g < nglyphs && first[g] == 0) {
            first[g] = u;
        }
    }
    hb_set_destroy(unicodes);
    hb_map_destroy(mapping);
    StrBuf entries = {0};
    size_t count = 0;
    for (uint32_t g = 0; g < nglyphs; ++g) {
        if (!used_bit(used, g)) {
            continue;
        }
        uint32_t text[16];
        size_t n = 0;
        if (first[g] != 0) {
            text[0] = first[g];
            n = 1;
        } else {
            char name[128];
            if (!hb_font_get_glyph_name(font, g, name, sizeof name) || !text_of_name(name, text, &n, 16)) {
                continue;
            }
        }
        strbuf_printf(&entries, "<%04X> <", (unsigned)g);
        for (size_t i = 0; i < n; ++i) {
            put_utf16_hex(&entries, text[i]);
        }
        strbuf_printf(&entries, ">\n");
        count += 1;
    }
    free(first);
    strbuf_printf(cmap, "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n/CIDSystemInfo <<\n/Registry (Adobe)\n"
                        "/Ordering (UCS)\n/Supplement 0\n>> def\n/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
                        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n");
    /* at most 100 entries to a block */
    size_t at = 0;
    size_t done = 0;
    while (done < count) {
        size_t block = count - done;
        if (block > 100) {
            block = 100;
        }
        strbuf_printf(cmap, "%zu beginbfchar\n", block);
        for (size_t i = 0; i < block; ++i) {
            size_t end = at;
            while (end < entries.length && entries.data[end] != '\n') {
                end += 1;
            }
            strbuf_append_bytes(cmap, entries.data + at, end + 1 - at);
            at = end + 1;
        }
        strbuf_printf(cmap, "endbfchar\n");
        done += block;
    }
    strbuf_printf(cmap, "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n");
    strbuf_free(&entries);
}

bool otf_font_write(TexState *s, long f, const uint8_t *used, size_t first_object, int level, StrBuf *out, size_t *offsets,
                    char *error, size_t error_cap) {
    const Font *tf = font_of(s, f);
    hb_face_t *face = otfont_face(s, f);
    unsigned upem = otfont_upem(s, f);
    uint32_t nglyphs = hb_face_get_glyph_count(face);
    bool cff = otfont_is_cff(tf->ot);
    hb_font_t *font = hb_font_create(face);
    hb_ot_font_set_funcs(font);
    hb_font_set_scale(font, (int)upem, (int)upem);
    /* the font program, its glyph ids kept */
    hb_subset_input_t *input = hb_subset_input_create_or_fail();
    if (input == NULL) {
        hb_font_destroy(font);
        snprintf(error, error_cap, "the font %s cannot be subset (out of memory)", tf->name);
        return false;
    }
    hb_set_t *glyphs = hb_subset_input_glyph_set(input);
    hb_set_add(glyphs, 0);
    for (uint32_t g = 0; g < nglyphs; ++g) {
        if (used_bit(used, g)) {
            hb_set_add(glyphs, g);
        }
    }
    hb_subset_input_set_flags(input, HB_SUBSET_FLAGS_RETAIN_GIDS | HB_SUBSET_FLAGS_NO_HINTING);
    hb_set_t *drop = hb_subset_input_set(input, HB_SUBSET_SETS_DROP_TABLE_TAG);
    static const char *const dropped[] = {"GSUB", "GPOS", "GDEF", "BASE", "JSTF", "MATH", "kern", "DSIG", "vhea", "vmtx", "VORG"};
    for (size_t i = 0; i < sizeof dropped / sizeof dropped[0]; ++i) {
        hb_set_add(drop, hb_tag_from_string(dropped[i], 4));
    }
    hb_face_t *subset = hb_subset_or_fail(face, input);
    hb_subset_input_destroy(input);
    if (subset == NULL) {
        hb_font_destroy(font);
        snprintf(error, error_cap, "the font %s cannot be subset by harfbuzz-subset", tf->name);
        return false;
    }
    hb_blob_t *program = hb_face_reference_blob(subset);
    unsigned program_length = 0;
    const char *program_data = hb_blob_get_data(program, &program_length);
    char name[200];
    ps_name(face, name, sizeof name);
    char tag[7];
    subset_tag(tf->name, used, tag);
    Descriptor d;
    descriptor_of(face, upem, &d);
    size_t base = out->length;
    size_t cid_obj = first_object + 1;
    size_t desc_obj = first_object + 2;
    size_t file_obj = first_object + 3;
    size_t tu_obj = first_object + 4;
    /* the Type 0 font */
    offsets[0] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n<<\n/Type /Font\n/Subtype /Type0\n/BaseFont /%s+%s\n/Encoding /Identity-H\n"
                       "/DescendantFonts [%zu 0 R]\n/ToUnicode %zu 0 R\n>>\nendobj\n", first_object, tag, name, cid_obj, tu_obj);
    /* the CIDFont: /W in runs of consecutive glyphs */
    offsets[1] = out->length - base;
    const char *subtype = "CIDFontType2";
    const char *file_key = "FontFile2";
    if (cff) {
        subtype = "CIDFontType0";
        file_key = "FontFile3";
    }
    strbuf_printf(out, "%zu 0 obj\n<<\n/Type /Font\n/Subtype /%s\n/BaseFont /%s+%s\n/CIDSystemInfo <<\n/Registry (Adobe)\n"
                       "/Ordering (Identity)\n/Supplement 0\n>>\n/FontDescriptor %zu 0 R\n", cid_obj, subtype, tag, name, desc_obj);
    if (!cff) {
        strbuf_printf(out, "/CIDToGIDMap /Identity\n");
    }
    strbuf_printf(out, "/W [");
    uint32_t g = 0;
    while (g < nglyphs) {
        if (!used_bit(used, g)) {
            g += 1;
            continue;
        }
        strbuf_printf(out, " %u [", (unsigned)g);
        bool first_in_run = true;
        while (g < nglyphs && used_bit(used, g)) {
            if (!first_in_run) {
                strbuf_printf(out, " ");
            }
            put_tenths(out, width_tenths(font, upem, g));
            first_in_run = false;
            g += 1;
        }
        strbuf_printf(out, "]");
    }
    strbuf_printf(out, " ]\n>>\nendobj\n");
    /* the descriptor */
    offsets[2] = out->length - base;
    strbuf_printf(out, "%zu 0 obj\n<<\n/Type /FontDescriptor\n/FontName /%s+%s\n/Flags 4\n/FontBBox [%d %d %d %d]\n/ItalicAngle %.3f\n"
                       "/Ascent %d\n/Descent %d\n/CapHeight %d\n/StemV 80\n/%s %zu 0 R\n>>\nendobj\n", desc_obj, tag, name,
                  d.bbox[0], d.bbox[1], d.bbox[2], d.bbox[3], d.italic_angle, d.ascent, d.descent, d.cap_height,
                  file_key, file_obj);
    /* the program */
    offsets[3] = out->length - base;
    char extra[64];
    if (cff) {
        snprintf(extra, sizeof extra, "/Subtype /OpenType\n");
    } else {
        snprintf(extra, sizeof extra, "/Length1 %u\n", program_length);
    }
    stream_object(out, file_obj, (const uint8_t *)program_data, program_length, level, extra);
    hb_blob_destroy(program);
    hb_face_destroy(subset);
    /* the ToUnicode CMap */
    offsets[4] = out->length - base;
    StrBuf cmap = {0};
    tounicode(face, font, used, nglyphs, &cmap);
    stream_object(out, tu_obj, cmap.data, cmap.length, level, "");
    strbuf_free(&cmap);
    hb_font_destroy(font);
    return true;
}
