/* Full documents are short-lived. The live worker sees only one-page PDFs. */
#include <math.h>
#include <png.h>
#include <poppler.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Lossless, but favour quick local delivery over compressing white space. */
static int send_png(cairo_surface_t *surface) {
    cairo_surface_flush(surface);
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        return 1;
    }
    png_infop info = png_create_info_struct(png);
    if (!info || setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return 1;
    }
    png_init_io(png, stdout);
    int height = cairo_image_surface_get_height(surface);
    png_set_IHDR(png, info, cairo_image_surface_get_width(surface), height, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 1);
    png_set_filter(png, PNG_FILTER_TYPE_BASE, PNG_FILTER_NONE);
    png_write_info(png, info);
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
    png_set_bgr(png);
    png_set_filler(png, 0, PNG_FILLER_AFTER);
#else
    png_set_filler(png, 0, PNG_FILLER_BEFORE);
#endif
    unsigned char *data = cairo_image_surface_get_data(surface);
    for (int y = 0; y < height; y++) {
        png_write_row(png, data + y * cairo_image_surface_get_stride(surface));
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    return fflush(stdout) != 0;
}

/* The browser echoes the serial of the raster it still has. If it matches,
 * only the changed rows need to cross the socket. Keep at most one page. */
static int rows(cairo_surface_t *surface, guint32 base, guint32 serial) {
    static cairo_surface_t *previous;
    static guint32 last;
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface);
    unsigned char *data = cairo_image_surface_get_data(surface);
    int first = 0, end = h;
    if (previous && base == last && cairo_image_surface_get_width(previous) == w &&
        cairo_image_surface_get_height(previous) == h) {
        unsigned char *old = cairo_image_surface_get_data(previous);
        while (first < end && !memcmp(old + first * stride, data + first * stride, stride)) {
            first++;
        }
        while (end > first && !memcmp(old + (end - 1) * stride, data + (end - 1) * stride, stride)) {
            end--;
        }
    }
    guint32 header[] = {GUINT32_TO_LE(w), GUINT32_TO_LE(h), GUINT32_TO_LE(first), GUINT32_TO_LE(end)};
    if (fwrite(header, sizeof header, 1, stdout) != 1) {
        return 1;
    }
    g_autofree guint8 *row = g_malloc(w * 4);
    for (int y = first; y < end; y++) {
        const guint32 *pixels = (const guint32 *)(data + y * stride);
        for (int x = 0; x < w; x++) {
            row[4 * x] = pixels[x] >> 16;
            row[4 * x + 1] = pixels[x] >> 8;
            row[4 * x + 2] = pixels[x];
            row[4 * x + 3] = 255;
        }
        if (fwrite(row, w * 4, 1, stdout) != 1) {
            return 1;
        }
    }
    if (previous) {
        cairo_surface_destroy(previous);
    }
    previous = cairo_surface_reference(surface);
    last = serial;
    return fflush(stdout) != 0;
}

static int render(const char *path, const char *page_number, int width, guint32 base, guint32 serial) {
    char *uri = g_filename_to_uri(path, NULL, NULL);
    if (!uri) {
        return 1;
    }
    PopplerDocument *doc = poppler_document_new_from_file(uri, NULL, NULL);
    g_free(uri);
    if (!doc) {
        return 1;
    }
    /* For forward sync the editor also needs the page width in PDF points. */
    bool metrics = strcmp(page_number, "metrics") == 0;
    if (metrics || strcmp(page_number, "sizes") == 0) {
        int count = poppler_document_get_n_pages(doc);
        for (int i = 0; i < count; ++i) {
            PopplerPage *page = poppler_document_get_page(doc, i);
            if (!page) {
                return 1;
            }
            double w, h;
            poppler_page_get_size(page, &w, &h);
            g_object_unref(page);
            if (!isfinite(w) || !isfinite(h) || w < 1 || h < 1) {
                return 1;
            }
            if (metrics) {
                printf("%.8g %.8g\n", h / w, w);
            } else {
                printf("%.8g\n", h / w);
            }
        }
        g_object_unref(doc);
        return count <= 0 || fflush(stdout) != 0;
    }
    int n = atoi(page_number);
    if (n < 1 || n > poppler_document_get_n_pages(doc)) {
        return 1;
    }
    PopplerPage *page = poppler_document_get_page(doc, n - 1);
    if (!page) {
        return 1;
    }
    double w, h;
    poppler_page_get_size(page, &w, &h);
    if (!isfinite(w) || !isfinite(h) || w < 1 || h < 1) {
        return 1;
    }
    if (width < 1 || width > 3072) {
        return 1;
    }
    double scale = fmin(width / w, 4096 / h);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, fmax(1, round(w * scale)),
                                                          fmax(1, round(h * scale)));
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_scale(cr, scale, scale);
    poppler_page_render(page, cr);
    int failed = cairo_status(cr) != CAIRO_STATUS_SUCCESS;
    if (!failed) {
        if (serial) {
            failed = rows(surface, base, serial);
        } else {
            failed = send_png(surface);
        }
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(page);
    g_object_unref(doc);
    return failed;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[2], "live")) {
        char line[128];
        while (fgets(line, sizeof line, stdin)) {
            unsigned page, width, base, serial;
            if (sscanf(line, "%u %u %u %u", &page, &width, &base, &serial) != 4 || !serial) {
                return 1;
            }
            g_autofree char *path = g_strdup_printf("%s.page-%u.pdf", argv[1], page);
            if (render(path, "1", width, base, serial)) {
                return 1;
            }
        }
        return 0;
    }
    if (argc != 3 && argc != 4) {
        return 1;
    }
    int width = 1250;
    if (argc == 4) {
        width = atoi(argv[3]);
    }
    return render(argv[1], argv[2], width, 0, 0);
}
