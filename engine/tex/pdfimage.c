/* Images for \pdfximage (M11): PNG, JPEG and PDF files read into the pieces of an image XObject.
 *
 * What is read at \pdfximage time is the header (the size, the resolution, the colour model) and, so that the PDF can be written
 * without the file, the stream: a PNG that pdfTeX would copy keeps its IDAT data and gets a predictor description, any other PNG
 * is decoded to samples (and an alpha channel, a palette with transparency, becomes a soft mask), a JPEG keeps its DCT data.
 * A PDF page becomes a form XObject with the objects it needs copied under numbers of their own (pdfimport.c).
 * The result is an Image the command turns into a PI_XIMAGE item; nothing here touches the interpreter state. */
#include "tex.h"
#include "pdfimage.h"

#include <math.h>
#include <string.h>
#include <zlib.h>

static void put(StrBuf *b, const char *t) { strbuf_append_text(b, t); }
static void putn(StrBuf *b, long v) { char t[32]; snprintf(t, sizeof t, "%ld", v); put(b, t); }
void image_free(Image *img) {
    free(img->dict.data); free(img->mask_dict.data); free(img->data); free(img->mask_data); free(img->extra.data);
    free(img->group_text.data);
    free(img->figure_fonts.data);
    free(img->font_keys.data);
    free(img->pdf_objects);
    memset(img, 0, sizeof *img);
}

static bool fail(Image *img, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(img->error, sizeof img->error, fmt, ap);
    va_end(ap);
    return false;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ---- PNG ---- */

static bool inflate_all(const uint8_t *in, size_t n, uint8_t **out, size_t expect) {
    uLongf len = (uLongf)expect;
    uint8_t *buf = xmalloc(expect ? expect : 1);
    if (uncompress(buf, &len, in, (uLong)n) != Z_OK || len != expect) { free(buf); return false; }
    *out = buf;
    return true;
}

static void hex(StrBuf *b, const uint8_t *d, size_t n) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) { strbuf_append(b, (uint8_t)digits[d[i] >> 4]); strbuf_append(b, (uint8_t)digits[d[i] & 15]); }
}

/* One pass of a PNG's image data: the size of its sub-image in pixels, its rows in bytes (without the filter byte), and where its
 * pixels go in the image (Adam7 for an interlaced file; one pass of the whole image for the others). */
typedef struct {
    size_t width;
    size_t height;
    size_t stride;
    size_t x0;
    size_t y0;
    size_t dx;
    size_t dy;
} PngPass;

/* The passes of an image of w x h pixels of bits_pp bits each: seven for an interlaced one, one for the others. Returns their number. */
static int png_passes(uint32_t w, uint32_t h, size_t bits_pp, bool interlaced, PngPass *passes) {
    static const size_t adam7[7][4] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
    if (!interlaced) {
        passes[0].width = w;
        passes[0].height = h;
        passes[0].x0 = 0;
        passes[0].y0 = 0;
        passes[0].dx = 1;
        passes[0].dy = 1;
        passes[0].stride = (w * bits_pp + 7) / 8;
        return 1;
    }
    for (int k = 0; k < 7; ++k) {
        PngPass *pass = &passes[k];
        pass->x0 = adam7[k][0];
        pass->y0 = adam7[k][1];
        pass->dx = adam7[k][2];
        pass->dy = adam7[k][3];
        pass->width = 0;
        pass->height = 0;
        if (w > pass->x0) {
            pass->width = (w - pass->x0 + pass->dx - 1) / pass->dx;
        }
        if (h > pass->y0) {
            pass->height = (h - pass->y0 + pass->dy - 1) / pass->dy;
        }
        pass->stride = (pass->width * bits_pp + 7) / 8;
        if (pass->width == 0) {
            pass->height = 0;           /* (an empty pass has no rows, not even their filter bytes) */
        }
    }
    return 7;
}

/* Undoes the scanline filters of `height` rows of `stride` bytes, each after its filter byte in `raw`, into `dst`; bpp is the
 * number of bytes of a pixel (at least 1). False on a filter that does not exist. */
static bool png_unfilter(const uint8_t *raw, size_t stride, size_t height, size_t bpp, uint8_t *dst_rows) {
    for (size_t y = 0; y < height; ++y) {
        const uint8_t *src = raw + y * (stride + 1) + 1;
        uint8_t *dst = dst_rows + y * stride;
        const uint8_t *up = NULL;
        if (y > 0) {
            up = dst - stride;
        }
        int filter = raw[y * (stride + 1)];
        for (size_t x = 0; x < stride; ++x) {
            int a = 0;
            int b = 0;
            int c = 0;
            if (x >= bpp) {
                a = dst[x - bpp];
            }
            if (up != NULL) {
                b = up[x];
                if (x >= bpp) {
                    c = up[x - bpp];
                }
            }
            int v = src[x];
            switch (filter) {
            case 0:
                break;
            case 1:
                v += a;
                break;
            case 2:
                v += b;
                break;
            case 3:
                v += (a + b) / 2;
                break;
            case 4: {
                int pa = abs(b - c);
                int pb = abs(a - c);
                int pc = abs(a + b - 2 * c);
                if (pa <= pb && pa <= pc) {
                    v += a;
                } else if (pb <= pc) {
                    v += b;
                } else {
                    v += c;
                }
                break;
            }
            default:
                return false;
            }
            dst[x] = (uint8_t)v;
        }
    }
    return true;
}

/* Puts the pixels of an interlaced pass (its unfiltered rows `sub`) where they go in the image `rows` (rows of `stride` bytes). */
static void png_scatter(const uint8_t *sub, const PngPass *pass, size_t bits_pp, size_t stride, uint8_t *rows) {
    for (size_t y = 0; y < pass->height; ++y) {
        const uint8_t *src = sub + y * pass->stride;
        uint8_t *dst = rows + (pass->y0 + y * pass->dy) * stride;
        for (size_t x = 0; x < pass->width; ++x) {
            size_t to = pass->x0 + x * pass->dx;
            if (bits_pp >= 8) {
                size_t bytes = bits_pp / 8;
                memcpy(dst + to * bytes, src + x * bytes, bytes);
                continue;
            }
            size_t from_bit = x * bits_pp;
            size_t to_bit = to * bits_pp;
            unsigned mask = (1u << bits_pp) - 1u;
            unsigned value = ((unsigned)src[from_bit / 8] >> (8 - bits_pp - from_bit % 8)) & mask;
            unsigned shift = (unsigned)(8 - bits_pp - to_bit % 8);
            dst[to_bit / 8] = (uint8_t)((dst[to_bit / 8] & ~(mask << shift)) | (value << shift));
        }
    }
}

static bool read_png(const uint8_t *f, size_t n, Image *img) {
    if (n < 33 || memcmp(f, "\x89PNG\r\n\x1a\n", 8)) return fail(img, "libpng: not a PNG file");
    uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    const uint8_t *plte = NULL, *trns = NULL;
    size_t nplte = 0, ntrns = 0;
    bool gamma_not_one = false;     /* a gAMA chunk with a gamma other than 1 (100000 in the file) */
    bool no_copy_chunk = false;     /* a chunk that keeps pdfTeX from copying the data: cHRM, iCCP, sBIT, sRGB, bKGD, hIST, sPLT */
    uint32_t xppm = 0, yppm = 0;
    int phys_unit = 0;
    StrBuf idat = {0};
    for (size_t p = 8; p + 12 <= n;) {
        uint32_t len = be32(f + p);
        const uint8_t *type = f + p + 4, *body = f + p + 8;
        if (p + 12 + len > n) { free(idat.data); return fail(img, "libpng: truncated file"); }
        if (!memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(body); h = be32(body + 4); depth = body[8]; ctype = body[9]; interlace = body[12];
        } else if (!memcmp(type, "PLTE", 4)) { plte = body; nplte = len / 3; }
        else if (!memcmp(type, "tRNS", 4)) { trns = body; ntrns = len; }
        else if (!memcmp(type, "IDAT", 4)) { for (uint32_t i = 0; i < len; ++i) strbuf_append(&idat, body[i]); }
        else if (!memcmp(type, "pHYs", 4) && len >= 9) { xppm = be32(body); yppm = be32(body + 4); phys_unit = body[8]; }
        else if (!memcmp(type, "gAMA", 4)) {
            if (len == 4 && be32(body) != 0 && be32(body) != 100000) {
                gamma_not_one = true;
            }
        } else if (!memcmp(type, "sRGB", 4) || !memcmp(type, "cHRM", 4) || !memcmp(type, "iCCP", 4) || !memcmp(type, "sBIT", 4) ||
                   !memcmp(type, "bKGD", 4) || !memcmp(type, "hIST", 4) || !memcmp(type, "sPLT", 4)) {
            no_copy_chunk = true;
        }
        else if (!memcmp(type, "IEND", 4)) break;
        p += 12 + len;
    }
    if (!w || !h || !depth) { free(idat.data); return fail(img, "libpng: no image header"); }
    img->kind = IMG_PNG;
    img->px_w = (int)w; img->px_h = (int)h;
    if (phys_unit == 1 && xppm && yppm) { img->xres = (long)(0.0254 * xppm + 0.5); img->yres = (long)(0.0254 * yppm + 0.5); }
    img->colordepth = depth;
    static const int channels[7] = {1, 0, 3, 1, 2, 0, 4};
    int ch = channels[ctype > 6 ? 1 : ctype];
    if (!ch) { free(idat.data); return fail(img, "libpng: bad colour type"); }
    bool alpha = ctype == 4 || ctype == 6;
    /* pdfTeX's writepng.c: a palette without tRNS is written as a palette image with the palette an object of its own; tRNS becomes
     * an alpha channel, and an alpha channel (PDF 1.4) a soft mask, an object of its own; an alpha channel in the file takes the
     * transparency group's number when the image is read, and the group is written with the first image written with a soft mask */
    bool palette_object = ctype == 3 && !trns;
    bool soft_mask = (alpha || trns != NULL) && img->minor >= 4;
    img->write_numbers = 0;
    if (palette_object) {
        img->write_numbers += 1;
    }
    if (soft_mask) {
        img->write_numbers += 1;
    }
    img->png_needs_group = soft_mask;
    /* what pdfTeX's read_png_info makes of the colour type: the /ProcSet of a page that shows the image, and the transparency group
     * it gives that page */
    if (ctype == 3) {
        img->procset = IMAGE_PROCSET_C | IMAGE_PROCSET_I;
    } else if (ctype == 0 || ctype == 4) {
        img->procset = IMAGE_PROCSET_B;
    } else {
        img->procset = IMAGE_PROCSET_C;
    }
    if (alpha && img->allow_group) {
        img->group = IMAGE_GROUP_PNG;
    }
    /* a PNG is copied (its IDAT data kept) as pdfTeX's write_png copies one: grey or RGB (not a palette), not interlaced, no
     * transparency, a gamma of 1 or none, and none of the chunks of no_copy_chunk */
    bool copy = (ctype == 0 || ctype == 2) && interlace == 0 && !trns && !gamma_not_one && !no_copy_chunk && (depth <= 8 || img->allow_16bit);
    const char *cs = ctype == 0 || ctype == 4 ? "/DeviceGray" : "/DeviceRGB";
    put(&img->dict, "/Type /XObject\n/Subtype /Image\n/Width "); putn(&img->dict, w);
    put(&img->dict, "\n/Height "); putn(&img->dict, h);
    if (copy) {
        put(&img->dict, "\n/BitsPerComponent "); putn(&img->dict, depth);
        put(&img->dict, "\n/ColorSpace ");
        put(&img->dict, cs);
        put(&img->dict, "\n/Filter /FlateDecode\n/DecodeParms << /Colors "); putn(&img->dict, ctype == 2 ? 3 : 1);
        put(&img->dict, " /Columns "); putn(&img->dict, w); put(&img->dict, " /BitsPerComponent "); putn(&img->dict, depth);
        put(&img->dict, " /Predictor 10 >>");
        img->data = idat.data; img->len = idat.length; idat.data = NULL;
        img->copied = true;
        return true;
    }
    /* decode: undo the scanline filters (of each of the seven passes of an interlaced file, whose pixels are then put in place:
     * pdfTeX's libpng reads such a file whole, and pdfTeX never copies one) */
    size_t bits_pp = (size_t)ch * (size_t)depth;
    size_t stride = (w * bits_pp + 7) / 8;
    size_t bpp = (bits_pp + 7) / 8;
    PngPass passes[7];
    int npasses = png_passes(w, h, bits_pp, interlace != 0, passes);
    size_t expect = 0;
    for (int k = 0; k < npasses; ++k) {
        expect += (passes[k].stride + 1) * passes[k].height;
    }
    uint8_t *raw = NULL;
    if (!inflate_all(idat.data, idat.length, &raw, expect)) {
        free(idat.data);
        return fail(img, "libpng: bad image data");
    }
    free(idat.data);
    uint8_t *rows = xmalloc(stride * h + 1);
    if (npasses == 1) {
        if (!png_unfilter(raw, stride, h, bpp, rows)) {
            free(raw);
            free(rows);
            return fail(img, "libpng: bad filter");
        }
    } else {
        memset(rows, 0, stride * h + 1);
        const uint8_t *at = raw;
        for (int k = 0; k < npasses; ++k) {
            const PngPass *pass = &passes[k];
            if (pass->width == 0 || pass->height == 0) {
                continue;
            }
            uint8_t *sub = xmalloc(pass->stride * pass->height + 1);
            if (!png_unfilter(at, pass->stride, pass->height, bpp, sub)) {
                free(sub);
                free(raw);
                free(rows);
                return fail(img, "libpng: bad filter");
            }
            png_scatter(sub, pass, bits_pp, stride, rows);
            free(sub);
            at += (pass->stride + 1) * pass->height;
        }
    }
    free(raw);
    /* What pdfTeX's libpng makes of the samples. Samples of 16 bits stay 16 bits where \pdfimagehicolor and the PDF version (1.5) allow
     * it, else they are cut to their high byte (png_set_strip_16). A palette with tRNS is expanded to RGB with its alpha, and grey or
     * RGB with tRNS gets an alpha that is 0 where the sample is the key and the most elsewhere (png_set_tRNS_to_alpha; grey of 1, 2
     * or 4 bits is first scaled to 8). The alpha becomes the soft mask, its high byte for 16 bits; below PDF 1.4 an alpha of the file
     * is dropped, and one made from tRNS is written into the samples after each pixel's colour (pdfTeX writes it so). */
    bool keep_16 = depth == 16 && img->allow_16bit;
    if (interlace != 0) {
        /* libpng's bytes of a row after pdfTeX's transformations (writepng.c warns of a large interlaced file, which it reads whole) */
        uint64_t sample_bytes = 1;
        if (keep_16) {
            sample_bytes = 2;
        }
        uint64_t row_bytes = 0;
        if (ctype == 3 && trns == NULL) {
            row_bytes = ((uint64_t)w * (uint64_t)depth + 7) / 8;
        } else if (ctype == 3) {
            row_bytes = (uint64_t)w * 4;
        } else if (ctype == 0 && trns == NULL && depth < 8) {
            row_bytes = ((uint64_t)w * (uint64_t)depth + 7) / 8;
        } else {
            uint64_t samples = (uint64_t)ch;
            if (trns != NULL) {
                samples += 1;
            } else if (alpha && img->minor < 4) {
                samples -= 1;
            }
            row_bytes = (uint64_t)w * samples * sample_bytes;
        }
        if ((uint64_t)h * row_bytes >= IMAGE_LARGE_INTERLACED_BYTES) {
            img->large_interlaced = true;
        }
    }
    size_t color_ch = (size_t)ch;
    if (alpha) {
        color_ch = (size_t)ch - 1;
    }
    StrBuf color = {0};
    StrBuf mask = {0};
    bool palette_expand = ctype == 3 && trns != NULL;
    bool key_alpha = (ctype == 0 || ctype == 2) && trns != NULL;
    int out_depth = 8;
    if (keep_16) {
        out_depth = 16;
    }
    if (ctype == 3 && !palette_expand) {
        /* the indices stay as they are, the palette goes into the colour space */
        strbuf_append_bytes(&color, rows, stride * h);
        out_depth = depth;
    } else if (depth < 8 && ctype == 0 && !key_alpha) {
        strbuf_append_bytes(&color, rows, stride * h);           /* grey of 1, 2 or 4 bits: kept */
        out_depth = depth;
    } else {
        int key[3] = {-1, -1, -1};
        if (ctype == 0 && key_alpha && ntrns >= 2) {
            key[0] = (trns[0] << 8) | trns[1];
        } else if (ctype == 2 && key_alpha && ntrns >= 6) {
            for (int c = 0; c < 3; ++c) {
                key[c] = (trns[2 * c] << 8) | trns[2 * c + 1];
            }
        }
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *row = rows + (size_t)y * stride;
            for (uint32_t x = 0; x < w; ++x) {
                int sample[4] = {0, 0, 0, 0};         /* each at the file's depth (the index, for a palette) */
                for (int c = 0; c < ch; ++c) {
                    if (depth == 16) {
                        size_t at = (x * (size_t)ch + (size_t)c) * 2;
                        sample[c] = (row[at] << 8) | row[at + 1];
                    } else if (depth == 8) {
                        sample[c] = row[x * (size_t)ch + (size_t)c];
                    } else {
                        size_t bit = (x * (size_t)ch + (size_t)c) * (size_t)depth;
                        sample[c] = (row[bit / 8] >> (8 - depth - (int)(bit % 8))) & ((1 << depth) - 1);
                    }
                }
                int pixel_alpha = 255;
                if (palette_expand) {
                    int idx = sample[0];
                    if ((size_t)idx >= nplte) {
                        idx = 0;
                    }
                    strbuf_append(&color, plte[idx * 3]);
                    strbuf_append(&color, plte[idx * 3 + 1]);
                    strbuf_append(&color, plte[idx * 3 + 2]);
                    if ((size_t)idx < ntrns) {
                        pixel_alpha = trns[idx];
                    }
                } else {
                    bool is_key = key_alpha;
                    for (size_t c = 0; c < color_ch; ++c) {
                        int v = sample[c];
                        if (key_alpha && v != key[c]) {
                            is_key = false;
                        }
                        if (depth == 16 && keep_16) {
                            strbuf_append(&color, (uint8_t)(v >> 8));
                            strbuf_append(&color, (uint8_t)(v & 255));
                        } else if (depth == 16) {
                            strbuf_append(&color, (uint8_t)(v >> 8));
                        } else if (depth < 8) {
                            strbuf_append(&color, (uint8_t)(v * 255 / ((1 << depth) - 1)));
                        } else {
                            strbuf_append(&color, (uint8_t)v);
                        }
                    }
                    if (alpha) {
                        pixel_alpha = sample[color_ch];
                        if (depth == 16) {
                            pixel_alpha = pixel_alpha >> 8;
                        }
                    } else if (is_key) {
                        pixel_alpha = 0;
                    }
                }
                bool has_alpha = alpha || palette_expand || key_alpha;
                if (has_alpha && img->minor >= 4) {
                    strbuf_append(&mask, (uint8_t)pixel_alpha);
                } else if (has_alpha && !alpha) {
                    /* (below PDF 1.4: the alpha made from tRNS goes into the samples, at the depth of the colour) */
                    strbuf_append(&color, (uint8_t)pixel_alpha);
                    if (keep_16) {
                        strbuf_append(&color, (uint8_t)pixel_alpha);
                    }
                }
            }
        }
    }
    free(rows);
    put(&img->dict, "\n/BitsPerComponent ");
    putn(&img->dict, out_depth);
    if (ctype == 3 && !palette_expand) {
        put(&img->dict, "\n/ColorSpace [/Indexed /DeviceRGB ");
        putn(&img->dict, (long)nplte - 1);
        put(&img->dict, " <");
        hex(&img->dict, plte, nplte * 3);
        put(&img->dict, ">]");
    } else if (palette_expand || ctype == 2 || ctype == 6) {
        put(&img->dict, "\n/ColorSpace /DeviceRGB");
    } else {
        put(&img->dict, "\n/ColorSpace /DeviceGray");
    }
    img->data = color.data; img->len = color.length; img->raw = true;
    if (mask.length) {
        put(&img->mask_dict, "/Type /XObject\n/Subtype /Image\n/Width "); putn(&img->mask_dict, w);
        put(&img->mask_dict, "\n/Height "); putn(&img->mask_dict, h);
        put(&img->mask_dict, "\n/BitsPerComponent 8\n/ColorSpace /DeviceGray");
        img->mask_data = mask.data; img->mask_len = mask.length;
    } else free(mask.data);
    return true;
}

/* ---- JPEG ---- */

/* An unsigned number of `count` bytes (2 or 4) at d[*at], in the byte order of an Exif block; false when it is not inside n bytes. */
static bool exif_number(const uint8_t *d, size_t n, size_t *at, int count, bool big_endian, uint32_t *value) {
    if (*at > n || n - *at < (size_t)count) {
        return false;
    }
    uint32_t v = 0;
    for (int i = 0; i < count; ++i) {
        int k = i;
        if (!big_endian) {
            k = count - 1 - i;
        }
        v = (v << 8) | d[*at + (size_t)k];
    }
    *at += (size_t)count;
    *value = v;
    return true;
}

/* The resolution of an Exif block (pdfTeX's read_APP1_Exif): the first directory's XResolution and YResolution (a rational, its
 * integer quotient; 72 when there is none) in the unit of ResolutionUnit (inch 2, centimetre 3), truncated. A block that does not
 * read leaves both 0. `d` is the block after its "Exif\0" signature. */
static void exif_resolution(const uint8_t *d, size_t n, long *xres, long *yres) {
    size_t at = 0;
    while (at < n && d[at] == 0) {
        at += 1;
    }
    size_t tiff = at;
    if (n - at < 2) {
        return;
    }
    bool big_endian = false;
    if (d[at] == 'M' && d[at + 1] == 'M') {
        big_endian = true;
    } else if (!(d[at] == 'I' && d[at + 1] == 'I')) {
        return;
    }
    at += 2;
    uint32_t magic = 0;
    uint32_t first = 0;
    if (!exif_number(d, n, &at, 2, big_endian, &magic) || magic != 42 || !exif_number(d, n, &at, 4, big_endian, &first)) {
        return;
    }
    at = tiff + first;
    uint32_t fields = 0;
    if (!exif_number(d, n, &at, 2, big_endian, &fields)) {
        return;
    }
    double x = 72.0;
    double y = 72.0;
    double unit = 1.0;
    uint32_t value = 0;
    uint32_t num = 0;
    uint32_t den = 0;
    for (uint32_t k = 0; k < fields; ++k) {
        uint32_t tag = 0;
        uint32_t type = 0;
        uint32_t count = 0;
        if (!exif_number(d, n, &at, 2, big_endian, &tag) || !exif_number(d, n, &at, 2, big_endian, &type) ||
            !exif_number(d, n, &at, 4, big_endian, &count) || n - at < 4) {
            return;
        }
        if (type == 1 || type == 7) {
            value = d[at];
            at += 4;
        } else if (type == 3) {
            if (!exif_number(d, n, &at, 2, big_endian, &value)) {
                return;
            }
            at += 2;
        } else if (type == 4 || type == 9) {
            if (!exif_number(d, n, &at, 4, big_endian, &value)) {
                return;
            }
        } else if (type == 5 || type == 10) {
            if (!exif_number(d, n, &at, 4, big_endian, &value)) {
                return;
            }
            size_t rational = tiff + value;
            if (!exif_number(d, n, &rational, 4, big_endian, &num) || !exif_number(d, n, &rational, 4, big_endian, &den)) {
                return;
            }
        } else {
            at += 4;
        }
        /* (pdfTeX keeps the numbers as int: the quotient is an integer division of signed values) */
        if (tag == 282 && den != 0) {
            x = (double)((int32_t)num / (int32_t)den);
        } else if (tag == 283 && den != 0) {
            y = (double)((int32_t)num / (int32_t)den);
        } else if (tag == 296) {
            if (value == 2) {
                unit = 1.0;
            } else if (value == 3) {
                unit = 2.54;
            }
        }
    }
    *xres = (long)(int)(x * unit);
    *yres = (long)(int)(y * unit);
}

/* The resolution pdfTeX's read_jpg_info reads: only from the marker right after SOI, a JFIF APP0 (dots per inch, or per centimetre
 * times 2.54 truncated; an aspect ratio alone gives none) or an Exif APP1; when one of the two is 0, the other is taken for both. */
static void jpeg_resolution(const uint8_t *f, size_t n, long *xres, long *yres) {
    *xres = 0;
    *yres = 0;
    if (n < 6 || f[2] != 0xff) {
        return;
    }
    size_t length = (size_t)f[4] << 8 | f[5];
    if (f[3] == 0xe0) {
        if (n < 18 || memcmp(f + 6, "JFIF\0", 5) != 0) {
            return;
        }
        int units = f[13];
        long x = (long)f[14] << 8 | f[15];
        long y = (long)f[16] << 8 | f[17];
        if (units == 1) {
            *xres = x;
            *yres = y;
        } else if (units == 2) {
            *xres = (long)(int)((double)x * 2.54);
            *yres = (long)(int)((double)y * 2.54);
        }
        if (*xres == 0 && *yres != 0) {
            *xres = *yres;
        }
        if (*yres == 0 && *xres != 0) {
            *yres = *xres;
        }
        return;
    }
    if (f[3] == 0xe1) {
        if (length < 2 + 6 || n < 11 || memcmp(f + 6, "Exif\0", 5) != 0) {
            return;
        }
        size_t block = length - 2 - 5;
        if (block > n - 11) {
            block = n - 11;
        }
        exif_resolution(f + 11, block, xres, yres);
    }
}

static bool read_jpeg(const uint8_t *f, size_t n, Image *img) {
    if (n < 4 || f[0] != 0xff || f[1] != 0xd8) return fail(img, "JPEG: not a JPEG file");
    int comps = 0, precision = 0, adobe = -1;
    uint32_t w = 0, h = 0;
    bool found = false;
    for (size_t p = 2; p + 4 <= n;) {
        if (f[p] != 0xff) { ++p; continue; }
        int m = f[p + 1];
        if (m == 0xff) { ++p; continue; }
        if (m == 0xd8 || (m >= 0xd0 && m <= 0xd7) || m == 0x01) { p += 2; continue; }
        size_t len = (size_t)f[p + 2] << 8 | f[p + 3];
        if (m == 0xee && len >= 14 && !memcmp(f + p + 4, "Adobe", 5)) adobe = f[p + 15];
        if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            precision = f[p + 4]; h = (uint32_t)f[p + 5] << 8 | f[p + 6]; w = (uint32_t)f[p + 7] << 8 | f[p + 8]; comps = f[p + 9];
            if (m != 0xc0 && m != 0xc1 && m != 0xc2) return fail(img, "JPEG: unsupported coding process");
            found = true;
            break;
        }
        p += 2 + len;
    }
    if (!found || !w || !h) return fail(img, "JPEG: no image header");
    img->kind = IMG_JPEG;
    img->px_w = (int)w; img->px_h = (int)h;
    jpeg_resolution(f, n, &img->xres, &img->yres);
    img->colordepth = precision;
    if (comps == 1) {
        img->procset = IMAGE_PROCSET_B;
    } else {
        img->procset = IMAGE_PROCSET_C;
    }
    put(&img->dict, "/Type /XObject\n/Subtype /Image\n/Width "); putn(&img->dict, w);
    put(&img->dict, "\n/Height "); putn(&img->dict, h);
    put(&img->dict, "\n/BitsPerComponent "); putn(&img->dict, precision);
    put(&img->dict, comps == 1 ? "\n/ColorSpace /DeviceGray" : comps == 3 ? "\n/ColorSpace /DeviceRGB" : "\n/ColorSpace /DeviceCMYK");
    if (comps == 4 && adobe >= 0) put(&img->dict, "\n/Decode [1 0 1 0 1 0 1 0]");
    put(&img->dict, "\n/Filter /DCTDecode");
    img->data = xmalloc(n); memcpy(img->data, f, n); img->len = n;
    return true;
}

/* ---- the entry point ---- */

bool image_read(TexState *s, const uint8_t *f, size_t n, int page, int pagebox, Image *img) {
    bool hicolor = (long)cell_get(s, CELL(REGION_INT, INT_PDFIMAGEHICOLOR)) > 0 && (long)cell_get(s, CELL(REGION_INT, INT_PDFMINORVERSION)) >= 5;
    memset(img, 0, sizeof *img);
    img->allow_16bit = hicolor;
    img->allow_group = (long)cell_get(s, CELL(REGION_INT, INT_PDFMINORVERSION)) >= 4;
    img->minor = (int)(long)cell_get(s, CELL(REGION_INT, INT_PDFMINORVERSION));
    if (n >= 8 && !memcmp(f, "\x89PNG", 4)) return read_png(f, n, img);
    if (n >= 2 && f[0] == 0xff && f[1] == 0xd8) return read_jpeg(f, n, img);
    if (n >= 5 && !memcmp(f, "%PDF-", 5)) return pdf_import(s, f, n, page, pagebox, img);
    return fail(img, "reading image file failed");
}
