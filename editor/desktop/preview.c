/* One page per process: do not retain a second copy of a large document. */
#include <poppler.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static cairo_status_t send_png(void *out, const unsigned char *data, unsigned n) {
    if (fwrite(data, 1, n, out) != n) {
        return CAIRO_STATUS_WRITE_ERROR;
    }
    return CAIRO_STATUS_SUCCESS;
}

int main(int argc, char **argv) {
    if (argc != 3) {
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
    double scale = fmin(1250 / w, 1900 / h);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, ceil(w * scale), ceil(h * scale));
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_scale(cr, scale, scale);
    poppler_page_render(page, cr);
    int failed = cairo_status(cr) != CAIRO_STATUS_SUCCESS;
    if (!failed) {
        failed = cairo_surface_write_to_png_stream(surface, send_png, stdout) != CAIRO_STATUS_SUCCESS;
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    g_object_unref(page);
    g_object_unref(doc);
    return failed;
}
