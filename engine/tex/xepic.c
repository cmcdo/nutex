/* The size XeTeX gives a PNG or JPEG picture (xepic.h): XeTeX's get_image_size_in_inches, with the readers of xdvipdfmx it uses
 * (png_get_bbox and jpeg_get_bbox). The density of a pixel is in big points: 1 when the file says nothing, 72 / 0.0254 / ppm for a
 * PNG whose pHYs is in pixels per metre, 72 / dpi for a JPEG's JFIF density in pixels per inch (72 / 2.54 / dpcm per centimetre), and
 * when it has no JFIF segment, 72 / dpi for the XResolution and YResolution of its Exif segment. The size is pixels times density
 * over 72, in single precision, as XeTeX keeps it. */
#include "xepic.h"

#include <string.h>

static uint32_t be16(const uint8_t *p) {
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool png_size(const uint8_t *f, size_t n, uint32_t *w, uint32_t *h, double *xd, double *yd) {
    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (n < 8 + 8 + 13 || memcmp(f, signature, 8) != 0) {
        return false;
    }
    size_t at = 8;
    bool have_header = false;
    *xd = 1.0;
    *yd = 1.0;
    while (at + 8 <= n) {
        uint32_t length = be32(f + at);
        const uint8_t *type = f + at + 4;
        if ((size_t)length > n - at - 8) {
            break;
        }
        const uint8_t *body = f + at + 8;
        if (memcmp(type, "IHDR", 4) == 0 && length >= 8) {
            *w = be32(body);
            *h = be32(body + 4);
            have_header = true;
        } else if (memcmp(type, "pHYs", 4) == 0 && length >= 9) {
            uint32_t xppm = be32(body);
            uint32_t yppm = be32(body + 4);
            if (body[8] == 1) {
                /* (libpng gives 0 pixels per metre for a pHYs of another unit, and xdvipdfmx a density of 1 then) */
                if (xppm != 0) {
                    *xd = 72.0 / 0.0254 / (double)xppm;
                }
                if (yppm != 0) {
                    *yd = 72.0 / 0.0254 / (double)yppm;
                }
            }
        } else if (memcmp(type, "IDAT", 4) == 0 || memcmp(type, "IEND", 4) == 0) {
            break;
        }
        if ((size_t)length + 12 > n - at) {
            break;
        }
        at += (size_t)length + 12;
    }
    return have_header;
}

/* One unsigned number of a TIFF directory entry, in the byte order of the block */
static uint32_t tiff_get(const uint8_t *p, size_t bytes, bool big) {
    uint32_t v = 0;
    for (size_t i = 0; i < bytes; ++i) {
        size_t k = i;
        if (!big) {
            k = bytes - 1 - i;
        }
        v = (v << 8) | p[k];
    }
    return v;
}

/* XResolution and YResolution of an Exif block (after its "Exif\0\0"), in dots per inch; false when it has neither */
static bool exif_dpi(const uint8_t *d, size_t n, double *xdpi, double *ydpi) {
    if (n < 8) {
        return false;
    }
    bool big = false;
    if (d[0] == 'M' && d[1] == 'M') {
        big = true;
    } else if (!(d[0] == 'I' && d[1] == 'I')) {
        return false;
    }
    uint32_t ifd = tiff_get(d + 4, 4, big);
    if ((size_t)ifd + 2 > n) {
        return false;
    }
    uint32_t count = tiff_get(d + ifd, 2, big);
    double x = 0.0;
    double y = 0.0;
    uint32_t unit = 2;
    for (uint32_t i = 0; i < count; ++i) {
        size_t entry = (size_t)ifd + 2 + 12 * (size_t)i;
        if (entry + 12 > n) {
            break;
        }
        uint32_t tag = tiff_get(d + entry, 2, big);
        uint32_t type = tiff_get(d + entry + 2, 2, big);
        if ((tag == 0x011a || tag == 0x011b) && type == 5) {
            uint32_t offset = tiff_get(d + entry + 8, 4, big);
            if ((size_t)offset + 8 > n) {
                continue;
            }
            uint32_t num = tiff_get(d + offset, 4, big);
            uint32_t den = tiff_get(d + offset + 4, 4, big);
            double value = 0.0;
            if (den != 0) {
                value = (double)num / (double)den;
            }
            if (tag == 0x011a) {
                x = value;
            } else {
                y = value;
            }
        } else if (tag == 0x0128 && type == 3) {
            unit = tiff_get(d + entry + 8, 2, big);
        }
    }
    if (x <= 0.0 || y <= 0.0) {
        return false;
    }
    if (unit == 3) {
        x *= 2.54;
        y *= 2.54;
    }
    *xdpi = x;
    *ydpi = y;
    return true;
}

static bool jpeg_size(const uint8_t *f, size_t n, uint32_t *w, uint32_t *h, double *xd, double *yd) {
    if (n < 4 || f[0] != 0xff || f[1] != 0xd8) {
        return false;
    }
    size_t at = 2;
    bool have_jfif = false;
    bool have_exif = false;
    int units = 0;
    double jx = 0.0;
    double jy = 0.0;
    double ex = 0.0;
    double ey = 0.0;
    while (at + 4 <= n) {
        if (f[at] != 0xff) {
            return false;
        }
        uint8_t marker = f[at + 1];
        if (marker == 0xff) {
            at += 1;
            continue;
        }
        if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
            at += 2;
            continue;
        }
        size_t length = be16(f + at + 2);
        if (length < 2 || length > n - at - 2) {
            return false;
        }
        const uint8_t *body = f + at + 4;
        size_t body_n = length - 2;
        bool is_sof = marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc;
        if (is_sof) {
            if (body_n < 5) {
                return false;
            }
            *h = be16(body + 1);
            *w = be16(body + 3);
            break;
        }
        if (marker == 0xe0 && body_n >= 12 && memcmp(body, "JFIF\0", 5) == 0 && !have_jfif) {
            have_jfif = true;
            units = body[7];
            jx = (double)be16(body + 8);
            jy = (double)be16(body + 10);
        } else if (marker == 0xe1 && body_n >= 6 && memcmp(body, "Exif\0", 5) == 0 && !have_exif) {
            have_exif = exif_dpi(body + 6, body_n - 6, &ex, &ey);
        }
        at += 2 + length;
    }
    if (at + 4 > n) {
        return false;
    }
    *xd = 1.0;
    *yd = 1.0;
    if (have_jfif) {
        if (units == 1) {
            *xd = 72.0 / jx;
            *yd = 72.0 / jy;
        } else if (units == 2) {
            *xd = 72.0 / 2.54 / jx;
            *yd = 72.0 / 2.54 / jy;
        }
    } else if (have_exif) {
        *xd = 72.0 / ex;
        *yd = 72.0 / ey;
    }
    return true;
}

bool xepic_size_inches(const uint8_t *data, size_t n, float *width_in, float *height_in) {
    uint32_t w = 0;
    uint32_t h = 0;
    double xd = 1.0;
    double yd = 1.0;
    bool ok = png_size(data, n, &w, &h, &xd, &yd);
    if (!ok) {
        ok = jpeg_size(data, n, &w, &h, &xd, &yd);
    }
    if (!ok) {
        return false;
    }
    *width_in = (float)((double)w * xd / 72.0);
    *height_in = (float)((double)h * yd / 72.0);
    return true;
}
