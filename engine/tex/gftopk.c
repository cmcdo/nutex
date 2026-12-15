/* GFtoPK's system-dependent part (gftopk.h): the GF file and the PK file in memory for gftopk_web.c, which tools/web2c.py
 * makes from engine/web/gftopk.web and engine/web/gftopk-nutex.ch. The state lives in this file's statics and in
 * gftopk_web.c's, so a mutex serialises the runs. */
#include "gftopk.h"
#include "gftopk_sys.h"

#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* GFtoPK's printed lines are kept up to this many bytes (only for the message of a failure). */
enum { GK_TEXT_MAX = 4096 };

struct GkText {
    char data[GK_TEXT_MAX];
    size_t len;
};

static struct GkText gk_text;
gkfile gk_output = &gk_text;

static pthread_mutex_t gk_lock = PTHREAD_MUTEX_INITIALIZER;
static jmp_buf gk_jmp;
static const uint8_t *gf_data;
static size_t gf_size;
static size_t gf_pos;
static uint8_t *pk_data;
static size_t pk_size;
static size_t pk_cap;
static bool gf_overrun;

static void text_append(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (gk_text.len + 1 >= GK_TEXT_MAX) {
            return;
        }
        gk_text.data[gk_text.len] = s[i];
        gk_text.len++;
    }
    gk_text.data[gk_text.len] = 0;
}

void gk_write_char(gkfile f, unsigned char c) {
    (void)f;
    char s = (char)c;
    text_append(&s, 1);
}

void gk_write_str(gkfile f, const char *s) {
    (void)f;
    text_append(s, strlen(s));
}

void gk_write_int_w(gkfile f, int32_t n, int32_t width) {
    (void)f;
    char s[32];
    int k = snprintf(s, sizeof s, "%*ld", (int)width, (long)n);
    if (k < 0) {
        return;
    }
    text_append(s, strlen(s));
}

void gk_write_ln(gkfile f) {
    (void)f;
    text_append("\n", 1);
}

bool gksys_at_end(void) {
    return gf_pos >= gf_size;
}

/* Pascal's read past the end of the file is an error; GFtoPK reads four bytes without looking (gf_signed_quad). */
int32_t gksys_next_byte(void) {
    if (gf_pos >= gf_size) {
        gf_overrun = true;
        gksys_jump();
    }
    int32_t b = gf_data[gf_pos];
    gf_pos++;
    return b;
}

int32_t gksys_gf_length(void) {
    return (int32_t)gf_size;
}

/* Knuth's set_pos: a place before the start or past the end is the end */
void gksys_seek(int32_t n) {
    if (n < 0 || (size_t)n > gf_size) {
        gf_pos = gf_size;
        return;
    }
    gf_pos = (size_t)n;
}

void gksys_put(int32_t byte) {
    pk_data = xgrow(pk_data, &pk_cap, pk_size + 1, 1, 4096);
    pk_data[pk_size] = (uint8_t)byte;
    pk_size++;
}

void gksys_jump(void) {
    longjmp(gk_jmp, 1);
}

bool gftopk_run(const uint8_t *gf, size_t gf_len, uint8_t **pk, size_t *pk_len, char *why, size_t why_size) {
    *pk = NULL;
    *pk_len = 0;
    if (gf_len > (size_t)INT32_MAX) {
        snprintf(why, why_size, "GF file of %zu bytes is too long", gf_len);
        return false;
    }
    if (pthread_mutex_lock(&gk_lock) != 0) {
        snprintf(why, why_size, "cannot lock GFtoPK");
        return false;
    }
    gf_data = gf;
    gf_size = gf_len;
    gf_pos = 0;
    pk_data = NULL;
    pk_size = 0;
    pk_cap = 0;
    gf_overrun = false;
    gk_text.len = 0;
    gk_text.data[0] = 0;
    gk_reset_globals();
    gk_alloc_arrays();
    bool ok = false;
    if (setjmp(gk_jmp) == 0) {
        gk_program();
        ok = true;
    }
    gk_free_arrays();
    if (ok) {
        *pk = pk_data;
        *pk_len = pk_size;
    } else {
        free(pk_data);
        if (gf_overrun) {
            snprintf(why, why_size, "GFtoPK: Bad GF file: Unexpected end of file!");
        } else {
            /* the last line printed is GFtoPK's message (abort) */
            const char *last = gk_text.data;
            for (size_t i = 0; i + 1 < gk_text.len; i++) {
                if (gk_text.data[i] == '\n') {
                    last = gk_text.data + i + 1;
                }
            }
            snprintf(why, why_size, "GFtoPK:%s", last);
        }
    }
    pk_data = NULL;
    gf_data = NULL;
    if (pthread_mutex_unlock(&gk_lock) != 0) {
        abort();
    }
    return ok;
}
