/* TECkit mappings (teckit.c): the compiled .tec files TeX Live ships (fonts/misc/xetex/fontmapping), read and run in NuTeX's own C as
 * XeTeX runs them on the text of a native word (\font\x="...:mapping=tex-text"). A mapping is made from the bytes of the file alone
 * and does not change afterwards. */
#ifndef NUTEX_TEX_TECKIT_H
#define NUTEX_TEX_TECKIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Teckit Teckit;

/* The mapping of a .tec file (compressed or not); NULL with the reason in `why` when it is not a mapping XeTeX could use as a
 * Unicode-to-Unicode converter, or uses a part of the format this reader does not implement (said in `why` as such). */
Teckit *teckit_load(const uint8_t *data, size_t length, char *why, size_t why_cap, bool *unimplemented);
void teckit_free(Teckit *t);
/* The forward mapping of `n` UTF-16 code units as one complete text (TECkit_ConvertBuffer with inputIsComplete): a malloc'd array of
 * *out_n code units. */
uint16_t *teckit_map(const Teckit *t, const uint16_t *in, size_t n, size_t *out_n);

#endif
