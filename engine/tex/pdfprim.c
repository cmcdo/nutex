#define _POSIX_C_SOURCE 200809L
/* pdfTeX's expandable string primitives (\pdfstrcmp, \pdfescapestring, \pdfmdfivesum, ...),
 * implemented from their documented behaviour and checked against the oracle. */
#include "tex.h"
#include "posixre.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* ---- MD5 (RFC 1321) ----
 * Streaming: tex_md5_update takes the input in pieces of any length, so that a caller hashes bytes where they lie (the writer's /ID
 * hashes the small bytes of the file, the digests of its blobs and the cross-reference table without joining them first), and
 * a state may be copied and continued (the writer keeps states at fixed points of its input, roadmap 5.53). The 64 steps of a
 * block are written out. */

static uint32_t md5_rol(uint32_t x, int c) {
    return (x << c) | (x >> (32 - c));
}

static uint32_t md5_f(uint32_t b, uint32_t c, uint32_t d) {
    return d ^ (b & (c ^ d));
}

static uint32_t md5_g(uint32_t b, uint32_t c, uint32_t d) {
    return c ^ (d & (b ^ c));
}

static uint32_t md5_h(uint32_t b, uint32_t c, uint32_t d) {
    return b ^ c ^ d;
}

static uint32_t md5_i(uint32_t b, uint32_t c, uint32_t d) {
    return c ^ (b | ~d);
}

static uint32_t md5_step(uint32_t a, uint32_t f, uint32_t x, uint32_t k, int shift, uint32_t b) {
    return b + md5_rol(a + f + x + k, shift);
}

static uint32_t md5_word(const uint8_t *p) {
    uint32_t w = (uint32_t)p[0];
    w |= (uint32_t)p[1] << 8;
    w |= (uint32_t)p[2] << 16;
    w |= (uint32_t)p[3] << 24;
    return w;
}

static void md5_block(uint32_t state[4], const uint8_t *block) {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {
        m[i] = md5_word(block + 4 * i);
    }
    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    a = md5_step(a, md5_f(b, c, d), m[0], 0xd76aa478u, 7, b);
    d = md5_step(d, md5_f(a, b, c), m[1], 0xe8c7b756u, 12, a);
    c = md5_step(c, md5_f(d, a, b), m[2], 0x242070dbu, 17, d);
    b = md5_step(b, md5_f(c, d, a), m[3], 0xc1bdceeeu, 22, c);
    a = md5_step(a, md5_f(b, c, d), m[4], 0xf57c0fafu, 7, b);
    d = md5_step(d, md5_f(a, b, c), m[5], 0x4787c62au, 12, a);
    c = md5_step(c, md5_f(d, a, b), m[6], 0xa8304613u, 17, d);
    b = md5_step(b, md5_f(c, d, a), m[7], 0xfd469501u, 22, c);
    a = md5_step(a, md5_f(b, c, d), m[8], 0x698098d8u, 7, b);
    d = md5_step(d, md5_f(a, b, c), m[9], 0x8b44f7afu, 12, a);
    c = md5_step(c, md5_f(d, a, b), m[10], 0xffff5bb1u, 17, d);
    b = md5_step(b, md5_f(c, d, a), m[11], 0x895cd7beu, 22, c);
    a = md5_step(a, md5_f(b, c, d), m[12], 0x6b901122u, 7, b);
    d = md5_step(d, md5_f(a, b, c), m[13], 0xfd987193u, 12, a);
    c = md5_step(c, md5_f(d, a, b), m[14], 0xa679438eu, 17, d);
    b = md5_step(b, md5_f(c, d, a), m[15], 0x49b40821u, 22, c);
    a = md5_step(a, md5_g(b, c, d), m[1], 0xf61e2562u, 5, b);
    d = md5_step(d, md5_g(a, b, c), m[6], 0xc040b340u, 9, a);
    c = md5_step(c, md5_g(d, a, b), m[11], 0x265e5a51u, 14, d);
    b = md5_step(b, md5_g(c, d, a), m[0], 0xe9b6c7aau, 20, c);
    a = md5_step(a, md5_g(b, c, d), m[5], 0xd62f105du, 5, b);
    d = md5_step(d, md5_g(a, b, c), m[10], 0x02441453u, 9, a);
    c = md5_step(c, md5_g(d, a, b), m[15], 0xd8a1e681u, 14, d);
    b = md5_step(b, md5_g(c, d, a), m[4], 0xe7d3fbc8u, 20, c);
    a = md5_step(a, md5_g(b, c, d), m[9], 0x21e1cde6u, 5, b);
    d = md5_step(d, md5_g(a, b, c), m[14], 0xc33707d6u, 9, a);
    c = md5_step(c, md5_g(d, a, b), m[3], 0xf4d50d87u, 14, d);
    b = md5_step(b, md5_g(c, d, a), m[8], 0x455a14edu, 20, c);
    a = md5_step(a, md5_g(b, c, d), m[13], 0xa9e3e905u, 5, b);
    d = md5_step(d, md5_g(a, b, c), m[2], 0xfcefa3f8u, 9, a);
    c = md5_step(c, md5_g(d, a, b), m[7], 0x676f02d9u, 14, d);
    b = md5_step(b, md5_g(c, d, a), m[12], 0x8d2a4c8au, 20, c);
    a = md5_step(a, md5_h(b, c, d), m[5], 0xfffa3942u, 4, b);
    d = md5_step(d, md5_h(a, b, c), m[8], 0x8771f681u, 11, a);
    c = md5_step(c, md5_h(d, a, b), m[11], 0x6d9d6122u, 16, d);
    b = md5_step(b, md5_h(c, d, a), m[14], 0xfde5380cu, 23, c);
    a = md5_step(a, md5_h(b, c, d), m[1], 0xa4beea44u, 4, b);
    d = md5_step(d, md5_h(a, b, c), m[4], 0x4bdecfa9u, 11, a);
    c = md5_step(c, md5_h(d, a, b), m[7], 0xf6bb4b60u, 16, d);
    b = md5_step(b, md5_h(c, d, a), m[10], 0xbebfbc70u, 23, c);
    a = md5_step(a, md5_h(b, c, d), m[13], 0x289b7ec6u, 4, b);
    d = md5_step(d, md5_h(a, b, c), m[0], 0xeaa127fau, 11, a);
    c = md5_step(c, md5_h(d, a, b), m[3], 0xd4ef3085u, 16, d);
    b = md5_step(b, md5_h(c, d, a), m[6], 0x04881d05u, 23, c);
    a = md5_step(a, md5_h(b, c, d), m[9], 0xd9d4d039u, 4, b);
    d = md5_step(d, md5_h(a, b, c), m[12], 0xe6db99e5u, 11, a);
    c = md5_step(c, md5_h(d, a, b), m[15], 0x1fa27cf8u, 16, d);
    b = md5_step(b, md5_h(c, d, a), m[2], 0xc4ac5665u, 23, c);
    a = md5_step(a, md5_i(b, c, d), m[0], 0xf4292244u, 6, b);
    d = md5_step(d, md5_i(a, b, c), m[7], 0x432aff97u, 10, a);
    c = md5_step(c, md5_i(d, a, b), m[14], 0xab9423a7u, 15, d);
    b = md5_step(b, md5_i(c, d, a), m[5], 0xfc93a039u, 21, c);
    a = md5_step(a, md5_i(b, c, d), m[12], 0x655b59c3u, 6, b);
    d = md5_step(d, md5_i(a, b, c), m[3], 0x8f0ccc92u, 10, a);
    c = md5_step(c, md5_i(d, a, b), m[10], 0xffeff47du, 15, d);
    b = md5_step(b, md5_i(c, d, a), m[1], 0x85845dd1u, 21, c);
    a = md5_step(a, md5_i(b, c, d), m[8], 0x6fa87e4fu, 6, b);
    d = md5_step(d, md5_i(a, b, c), m[15], 0xfe2ce6e0u, 10, a);
    c = md5_step(c, md5_i(d, a, b), m[6], 0xa3014314u, 15, d);
    b = md5_step(b, md5_i(c, d, a), m[13], 0x4e0811a1u, 21, c);
    a = md5_step(a, md5_i(b, c, d), m[4], 0xf7537e82u, 6, b);
    d = md5_step(d, md5_i(a, b, c), m[11], 0xbd3af235u, 10, a);
    c = md5_step(c, md5_i(d, a, b), m[2], 0x2ad7d2bbu, 15, d);
    b = md5_step(b, md5_i(c, d, a), m[9], 0xeb86d391u, 21, c);
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void tex_md5_init(TexMd5 *m) {
    m->state[0] = 0x67452301u;
    m->state[1] = 0xefcdab89u;
    m->state[2] = 0x98badcfeu;
    m->state[3] = 0x10325476u;
    m->length = 0;
    m->filled = 0;
}

void tex_md5_update(TexMd5 *m, const uint8_t *data, size_t length) {
    m->length += length;
    size_t at = 0;
    if (m->filled > 0) {
        size_t take = 64 - m->filled;
        if (take > length) {
            take = length;
        }
        memcpy(m->block + m->filled, data, take);
        m->filled += take;
        at = take;
        if (m->filled < 64) {
            return;
        }
        md5_block(m->state, m->block);
        m->filled = 0;
    }
    while (length - at >= 64) {
        md5_block(m->state, data + at);
        at += 64;
    }
    if (at < length) {
        memcpy(m->block, data + at, length - at);
        m->filled = length - at;
    }
}

void tex_md5_final(TexMd5 *m, uint8_t out[16]) {
    uint64_t bits = m->length * 8;
    uint8_t pad[72];
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80;
    size_t pad_length = 64 - m->filled;
    if (pad_length < 9) {
        pad_length += 64;
    }
    for (int i = 0; i < 8; ++i) {
        pad[pad_length - 8 + (size_t)i] = (uint8_t)(bits >> (8 * i));
    }
    uint64_t length = m->length;
    tex_md5_update(m, pad, pad_length);
    m->length = length;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            out[4 * i + j] = (uint8_t)(m->state[i] >> (8 * j));
        }
    }
}

void tex_md5(const uint8_t *data, size_t length, uint8_t out[16]) {
    TexMd5 m;
    tex_md5_init(&m);
    tex_md5_update(&m, data, length);
    tex_md5_final(&m, out);
}

/* ---- helpers ---- */

/* Scans {balanced text} with full expansion and returns it printed as a string. */
static StrBuf *scan_text_string(TexState *s) {
    TokList *l = scan_toks(s, false, true);
    StrBuf *text = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = text;
    token_show(s, l);
    s->capture = saved;
    toklist_release(l);
    return text;
}

static void put(StrBuf *out, const char *text) { for (; *text; ++text) strbuf_append(out, (uint8_t)*text); }

static void put_hex(StrBuf *out, const uint8_t *data, size_t n) {
    static const char digits[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; ++i) { strbuf_append(out, (uint8_t)digits[data[i] >> 4]); strbuf_append(out, (uint8_t)digits[data[i] & 15]); }
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *c_string(const StrBuf *b) {
    char *p = xmalloc(b->length + 1);
    if (b->length) memcpy(p, b->data, b->length);
    p[b->length] = 0;
    return p;
}

static void date_string(TexState *s, StrBuf *out, time_t when) {
    struct tm tmv;
    char text[64];
    if (s->start_utc) {                 /* SOURCE_DATE_EPOCH: pdfTeX writes UTC with a Z */
        gmtime_r(&when, &tmv);
        strftime(text, sizeof text, "D:%Y%m%d%H%M%SZ", &tmv);
        put(out, text);
        return;
    }
    localtime_r(&when, &tmv);
    strftime(text, sizeof text, "D:%Y%m%d%H%M%S", &tmv);
    put(out, text);
    char zone[16];
    strftime(zone, sizeof zone, "%z", &tmv);
    if (strlen(zone) == 5) { snprintf(text, sizeof text, "%c%c%c'%c%c'", zone[0], zone[1], zone[2], zone[3], zone[4]); put(out, text); }
}

static long pdf_match(TexState *s);
static void pdf_last_match(TexState *s, StrBuf *out);

/* True when `path` names the job's transcript, ⟨\jobname⟩.log */
static bool is_own_log(TexState *s, const char *path) {
    if (s->jobname == NULL) {
        return false;
    }
    size_t n = strlen(s->jobname);
    if (strncmp(path, s->jobname, n) != 0) {
        return false;
    }
    return strcmp(path + n, ".log") == 0;
}

/* Called by conv_toks for the pdfTeX convert codes; the result goes to `out`. */
bool pdf_convert(TexState *s, int code, StrBuf *out) {
    switch (code) {
    case CONV_PDFTEXREVISION: put(out, "29"); return true;
    case CONV_PDFTEXBANNER: put(out, "This is pdfTeX, Version 3.141592653-2.6-1.40.29 (TeX Live 2026) kpathsea version 6.4.2"); return true;
    case CONV_PDFCREATIONDATE: date_string(s, out, (time_t)s->start_time); return true;
    case CONV_PDFSTRCMP: {
        StrBuf *a = scan_text_string(s), *b = scan_text_string(s);
        size_t n = a->length < b->length ? a->length : b->length;
        int r = n ? memcmp(a->data, b->data, n) : 0;
        if (r == 0) r = a->length < b->length ? -1 : a->length > b->length ? 1 : 0;
        r = r < 0 ? -1 : r > 0 ? 1 : 0;
        char t[8];
        snprintf(t, sizeof t, "%d", r);
        put(out, t);
        sb_free(s, b); sb_free(s, a);
        return true;
    }
    case CONV_PDFESCAPESTRING: {
        StrBuf *a = scan_text_string(s);
        for (size_t i = 0; i < a->length; ++i) {
            uint8_t c = a->data[i];
            if (c == '(' || c == ')' || c == '\\') { strbuf_append(out, '\\'); strbuf_append(out, c); }
            else if (c <= ' ' || c > '~') {
                char t[8];
                snprintf(t, sizeof t, "\\%03o", c);
                put(out, t);
            } else strbuf_append(out, c);
        }
        sb_free(s, a);
        return true;
    }
    case CONV_PDFESCAPENAME: {
        StrBuf *a = scan_text_string(s);
        for (size_t i = 0; i < a->length; ++i) {
            uint8_t c = a->data[i];
            if (c <= ' ' || c >= 127 || strchr("#%()/<>[]{}", c)) {
                char t[8];
                snprintf(t, sizeof t, "#%02X", c);
                put(out, t);
            } else strbuf_append(out, c);
        }
        sb_free(s, a);
        return true;
    }
    case CONV_PDFESCAPEHEX: {
        StrBuf *a = scan_text_string(s);
        put_hex(out, a->data, a->length);
        sb_free(s, a);
        return true;
    }
    case CONV_PDFUNESCAPEHEX: {
        StrBuf *a = scan_text_string(s);
        int hi = -1;
        for (size_t i = 0; i < a->length; ++i) {
            int d = hex_digit(a->data[i]);
            if (d < 0) continue;
            if (hi < 0) hi = d; else { strbuf_append(out, (uint8_t)(hi * 16 + d)); hi = -1; }
        }
        if (hi >= 0) strbuf_append(out, (uint8_t)(hi * 16));
        sb_free(s, a);
        return true;
    }
    case CONV_PDFMDFIVESUM: {
        bool file = scan_keyword(s, "file");
        StrBuf *a = scan_text_string(s);
        uint8_t digest[16];
        if (file) {
            char *path = c_string(a);
            uint8_t *data;
            size_t length;
            char *found;
            if (find_input_file(s, path, &found, &data, &length, false)) { tex_md5(data, length, digest); free(data); free(found); put_hex(out, digest, 16); }
            free(path);
        } else {
            tex_md5(a->data, a->length, digest);
            put_hex(out, digest, 16);
        }
        sb_free(s, a);
        return true;
    }
    case CONV_PDFFILESIZE: case CONV_PDFFILEMODDATE: {
        StrBuf *a = scan_text_string(s);
        char *path = c_string(a);
        uint8_t *data;
        size_t length;
        char *found;
        if (find_input_file(s, path, &found, &data, &length, true)) {      /* (the length; the date is the mtime cell's) */
            free(data);
            if (code == CONV_PDFFILESIZE) { char t[32]; snprintf(t, sizeof t, "%zu", length); put(out, t); }
            else {
                long mtime = file_mtime(s, found);
                if (mtime >= 0) date_string(s, out, (time_t)mtime);
            }
            free(found);
        } else if (code == CONV_PDFFILEMODDATE && is_own_log(s, path)) {
            /* the transcript, which the TeX programs have open on the disk while the job runs: made when the job began */
            date_string(s, out, (time_t)s->start_time);
        }
        free(path);
        sb_free(s, a);
        return true;
    }
    case CONV_PDFFILEDUMP: {
        long offset = 0, length = 0;
        bool have_length = false;
        for (;;) {
            if (scan_keyword(s, "offset")) { offset = scan_int(s); continue; }
            if (scan_keyword(s, "length")) { length = scan_int(s); have_length = true; continue; }
            break;
        }
        StrBuf *a = scan_text_string(s);
        char *path = c_string(a);
        uint8_t *data;
        size_t size;
        char *found;
        if (find_input_file(s, path, &found, &data, &size, false)) {
            free(found);
            if (offset < 0) offset = 0;
            if ((size_t)offset < size) {
                size_t avail = size - (size_t)offset;
                size_t n = have_length && length >= 0 && (size_t)length < avail ? (size_t)length : (have_length && length < 0 ? 0 : avail);
                if (!have_length) n = 0;
                put_hex(out, data + offset, n);
            }
            free(data);
        }
        free(path);
        sb_free(s, a);
        return true;
    }
    case CONV_PDFUNIFORMDEVIATE: {
        long x = scan_int(s);
        char text[32];
        snprintf(text, sizeof text, "%ld", pdf_unif_rand(s, x));
        put(out, text);
        return true;
    }
    case CONV_PDFNORMALDEVIATE:
        tex_unsupported(s, "\\pdfnormaldeviate (it needs MetaPost's fixed-point logarithm table)");
        return true;
    case CONV_PDFMATCH: {
        char text[16];
        snprintf(text, sizeof text, "%ld", (long)pdf_match(s));
        put(out, text);
        return true;
    }
    case CONV_PDFLASTMATCH: pdf_last_match(s, out); return true;
    case CONV_PDFFONTSIZE: pdf_conv_fontsize(s, out); return true;
    case CONV_LEFTMARGINKERN: pdf_conv_marginkern(s, out, true); return true;
    case CONV_RIGHTMARGINKERN: pdf_conv_marginkern(s, out, false); return true;
    case CONV_PDFPAGEREF: {
        char text[32];
        snprintf(text, sizeof text, "%ld", pdf_pageref(s));
        put(out, text);
        return true;
    }
    case CONV_PDFCOLORSTACKINIT: {
        char text[32];
        snprintf(text, sizeof text, "%ld", pdf_colorstack_init(s));
        put(out, text);
        return true;
    }
    default:
        tex_unsupported(s, "\\%s", prim_name(CMD_CONVERT, code));
        return true;
    }
}

/* ---- \pdfmatch and \pdflastmatch (pdfTeX's utils.c: matchstrings, getmatch) ----
 * pdfTeX hands the pattern to the C library's regcomp (REG_EXTENDED, with REG_ICASE for icase) and regexec; posixre.c gives the
 * GNU library's results. The offsets of the last match, and the string it was in, are kept in the identity table and named by the
 * PSEUDO cell PS_LASTMATCH, so that they are state like any other: a later \pdflastmatch reads them. The record: the subcount
 * (4 bytes, little-endian), then for each subexpression up to it that regexec reported, "so->text" and a NUL, "-1->" for one
 * that did not take part. A failed match, or none yet, is the cell's 0. */
enum { MATCH_HEAD_BYTES = 4 };

static void match_store(TexState *s, const StrBuf *str, uint32_t subcount, size_t used, const long *starts, const long *ends) {
    StrBuf *out = sb_new(s);
    for (int k = 0; k < MATCH_HEAD_BYTES; ++k) {
        strbuf_append(out, (uint8_t)((subcount >> (8 * k)) & 0xff));
    }
    for (size_t k = 0; k < used; ++k) {
        long a = starts[k];
        long b = ends[k];
        if (a < 0 || b < a || (size_t)b > str->length) {
            put(out, "-1->");                   /* (getmatch: no starting position, not found) */
        } else {
            char head[48];
            snprintf(head, sizeof head, "%ld->", a);
            put(out, head);
            for (long i = a; i < b; ++i) {
                strbuf_append(out, str->data[i]);
            }
        }
        strbuf_append(out, 0);
    }
    uint32_t id = ident_intern(s, 0, HK_MATCH_, 0, out->data, out->length);
    cell_set(s, CELL(REGION_PSEUDO, PS_LASTMATCH), id, true);
    sb_free(s, out);
}

/* \pdfmatch [icase] [subcount n] {pattern} {string}: 1 for a match, 0 for none, -1 for a pattern that is wrong */
static long pdf_match(TexState *s) {
    bool icase = scan_keyword(s, "icase");
    long subcount = -1;
    if (scan_keyword(s, "subcount")) {
        subcount = scan_int(s);
    }
    if (subcount < 0) {
        subcount = 10;                          /* (DEFAULT_SUB_MATCH_COUNT) */
    }
    StrBuf *pat = scan_text_string(s);
    StrBuf *str = scan_text_string(s);
    PosixRe *re = NULL;
    const char *message = NULL;
    PosixReStatus status = posixre_compile(pat->data, pat->length, icase, &re, &message);
    long result = 0;
    switch (status) {
    case POSIXRE_ERROR: {
        /* (the last match is kept: pdfTeX changes nothing when regcomp fails) */
        char text[96];
        snprintf(text, sizeof text, "\\pdfmatch: %s", message);
        pdf_warn(s, true, NULL, text, NULL, "");
        result = -1;
        break;
    }
    case POSIXRE_BACKREF:
        tex_unsupported(s, "\\pdfmatch with a back reference (\\1 to \\9) in its pattern");
        break;
    case POSIXRE_TOO_BIG:
        tex_unsupported(s, "\\pdfmatch with a pattern of more than %d nodes", (int)POSIXRE_MAX_NODES);
        break;
    case POSIXRE_OK: {
        size_t groups = posixre_groups(re) + 1;
        size_t used = (size_t)subcount;
        if (used > groups) {
            used = groups;                      /* (regexec sets the ones past these to -1) */
        }
        long *starts = xmalloc((used + 1) * sizeof *starts);
        long *ends = xmalloc((used + 1) * sizeof *ends);
        PosixReResult found = posixre_exec(re, str->data, str->length, used, starts, ends);
        switch (found) {
        case POSIXRE_MATCH: {
            /* (getmatch reads the string as a C string: up to its first NUL) */
            const uint8_t *nul = memchr(str->data, 0, str->length);
            if (nul != NULL) {
                str->length = (size_t)(nul - str->data);
            }
            match_store(s, str, (uint32_t)subcount, used, starts, ends);
            result = 1;
            break;
        }
        case POSIXRE_NO_MATCH:
            cell_set(s, CELL(REGION_PSEUDO, PS_LASTMATCH), 0, true);
            result = 0;
            break;
        case POSIXRE_LIMIT:
            tex_unsupported(s, "\\pdfmatch on a pattern and string that need more than %ld steps", (long)POSIXRE_MAX_WORK);
            break;
        }
        free(starts);
        free(ends);
        posixre_free(re);
        break;
    }
    }
    sb_free(s, str);
    sb_free(s, pat);
    return result;
}

/* \pdflastmatch n */
static void pdf_last_match(TexState *s, StrBuf *out) {
    long n = scan_int(s);
    if (n < 0) {
        print_err(s, "Bad match number");
        int_error(s, n);
        n = 0;
    }
    uint32_t id = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_LASTMATCH));
    if (id == 0) {
        put(out, "-1->");
        return;
    }
    const HyphNode *h = ident_node(s, id);
    if (h->length < MATCH_HEAD_BYTES) {
        tex_fatal(s, "This can't happen (%s)", "pdflastmatch");
    }
    uint32_t subcount = 0;
    for (int k = 0; k < MATCH_HEAD_BYTES; ++k) {
        subcount |= (uint32_t)h->data[k] << (8 * k);
    }
    if ((uint64_t)n >= subcount) {
        put(out, "-1->");                       /* (past the subcount: not found by definition) */
        return;
    }
    size_t at = MATCH_HEAD_BYTES;
    for (long k = 0; k < n && at < h->length; ++k) {
        while (at < h->length && h->data[at] != 0) {
            ++at;
        }
        ++at;
    }
    if (at >= h->length) {
        put(out, "-1->");                       /* (one regexec was not asked for: past the subexpressions) */
        return;
    }
    while (at < h->length && h->data[at] != 0) {
        strbuf_append(out, h->data[at]);
        ++at;
    }
}
