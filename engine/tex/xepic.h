/* The natural size of a picture as XeTeX's \XeTeXpicfile takes it (xepic.c). */
#ifndef NUTEX_TEX_XEPIC_H
#define NUTEX_TEX_XEPIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The size of a PNG or JPEG file's picture in inches, as XeTeX's get_image_size_in_inches gives it. False when the bytes are neither
 * (or do not read). */
bool xepic_size_inches(const uint8_t *data, size_t n, float *width_in, float *height_in);

#endif
