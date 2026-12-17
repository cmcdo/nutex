/* One page per process: do not retain a second copy of a large document. */
#include <poppler.h>
#include <png.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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
    png_set_IHDR(png, info, cairo_image_surface_get_width(surface), height, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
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

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        return 1;
    }
    char *uri = g_filename_to_uri(argv[1], NULL, NULL);
    if (!uri) {
        return 1;
    }
    PopplerDocument *doc = poppler_document_new_from_file(uri, NULL, NULL);
    g_free(uri);
    if (!doc) {
        return 1;
    }
    /* The viewer needs the aspect ratios, not a bitmap of every page. */
    if (strcmp(argv[2], "sizes") == 0) {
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
            printf("%.8g\n", h / w);
        }
        g_object_unref(doc);
        return count <= 0 || fflush(stdout) != 0;
    }
    int n = atoi(argv[2]);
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
    int width = 1250;
    if (argc == 4) {
        width = atoi(argv[3]);
    }
    if (width < 1 || width > 3072) {
        return 1;
    }
    double scale = fmin(width / w, 4096 / h);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, fmax(1, round(w * scale)), fmax(1, round(h * scale)));
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_scale(cr, scale, scale);
    poppler_page_render(page, cr);
    int failed = cairo_status(cr) != CAIRO_STATUS_SUCCESS;
    if (!failed) {
        failed = send_png(surface);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(page);
    g_object_unref(doc);
    return failed;
}
