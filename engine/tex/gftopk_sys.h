/* What gftopk_web.c (made by tools/web2c.py from engine/web/gftopk.web and gftopk-nutex.ch) calls: the system-dependent part
 * of GFtoPK, in gftopk.c. Internal to those two files. */
#ifndef NUTEX_TEX_GFTOPK_SYS_H
#define NUTEX_TEX_GFTOPK_SYS_H

#include <stdbool.h>
#include <stdint.h>

#include "xalloc.h"

/* Pascal's output: what GFtoPK prints, kept for its message when it fails */
typedef struct GkText *gkfile;
extern gkfile gk_output;
void gk_write_char(gkfile f, unsigned char c);
void gk_write_str(gkfile f, const char *s);
void gk_write_int_w(gkfile f, int32_t n, int32_t width);
void gk_write_ln(gkfile f);

/* the GF file read and the PK file written */
bool gksys_at_end(void);
int32_t gksys_next_byte(void);
int32_t gksys_gf_length(void);
void gksys_seek(int32_t n);
void gksys_put(int32_t byte);
void gksys_jump(void);
#define gksys_eof gksys_at_end()
#define gksys_byte gksys_next_byte()
#define gksys_length gksys_gf_length()

/* Pascal's round, half away from zero */
static inline int32_t round_(double x) {
    if (x >= 0.0) {
        return (int32_t)(x + 0.5);
    }
    return -(int32_t)(-x + 0.5);
}

void gk_program(void);
void gk_alloc_arrays(void);
void gk_free_arrays(void);
void gk_reset_globals(void);

#endif
