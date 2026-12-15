/* PDF pages as images (M11): \pdfximage of a .pdf file.
 *
 * The file is read with a small reader (classic cross-reference tables and cross-reference streams, object streams, the PNG and
 * TIFF predictors of Flate streams); the page asked for is turned into a form XObject: its content, the box as /BBox (and a
 * /Matrix moving the box to the origin), and the resources, which are written into the dictionary with every indirect reference
 * replaced by a marker \001 N \002 (N counts the objects copied, from 1). The objects the resources need are copied the same
 * way, one by one: each is stored as a 32 bit length and the bytes of the object (the dictionary or value, and a stream with
 * its /Length made direct). The writer gives the copies numbers of their own and replaces the markers (pdfout.c, write_image).
 * Names, strings and real numbers are read into their values and written again as pdfTeX's copyObject writes them, so that no
 * byte of a string can be taken for a marker. The page's Type 1 fonts that pdfTeX replaces by its own when the map names them are
 * recorded as well (figure_fonts, below). */
#include "tex.h"
#include "pdfimage.h"
#include "figfont.h"

#include <math.h>
#include <string.h>
#include <zlib.h>

typedef enum { O_NULL, O_BOOL, O_INT, O_REAL, O_NAME, O_STR, O_ARR, O_DICT, O_REF } OType;
typedef struct Obj Obj;
struct Obj {
    OType t;
    double v;                   /* a number, a boolean, the number of a reference */
    char *s; size_t slen;       /* a name or a string */
    Obj **items; char **keys; size_t n, cap;   /* an array or a dictionary */
    bool stream; size_t soff, slen_raw;        /* a dictionary that has a stream: where it is in the file */
    Obj *decoded_owner;
};

typedef struct { int type; long a, b; } XEnt;
typedef struct Reader {
    const uint8_t *d;
    size_t n;
    XEnt *x;
    size_t nx;
    Obj *trailer;
    Obj **cache;
    void **pool; size_t npool, poolcap;
    struct { long stm; uint8_t *data; size_t len; long first, count; } os;     /* the object stream that was decoded last */
    char err[200];
} Reader;

static void *pool_add(Reader *r, void *p) {
    r->pool = xgrow(r->pool, &r->poolcap, r->npool + 1, sizeof *r->pool, 256);
    r->pool[r->npool++] = p;
    return p;
}
static Obj *obj_new(Reader *r, OType t) { Obj *o = xcalloc(1, sizeof *o); o->t = t; pool_add(r, o); return o; }

static void reader_free(Reader *r) {
    for (size_t i = 0; i < r->npool; ++i) {
        Obj *o = r->pool[i];
        (void)o;
    }
    /* objects are allocated with xcalloc and their members with xmalloc: free them all */
    for (size_t i = 0; i < r->npool; ++i) {
        Obj *o = r->pool[i];
        if (!o) continue;
        free(o->s); free(o->items);
        if (o->keys) { for (size_t k = 0; k < o->n; ++k) free(o->keys[k]); free(o->keys); }
        free(o);
    }
    free(r->pool); free(r->x); free(r->cache); free(r->os.data);
}

static bool is_ws(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0; }
static bool is_delim(int c) { return strchr("()<>[]{}/%", c) != NULL && c != 0; }

static void skip_ws(const uint8_t *d, size_t n, size_t *p) {
    while (*p < n) {
        if (is_ws(d[*p])) ++*p;
        else if (d[*p] == '%') { while (*p < n && d[*p] != '\n' && d[*p] != '\r') ++*p; }
        else break;
    }
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* A name as pdfTeX's reader (xpdf) has it: every #xx replaced by its byte. The name stops at a NUL byte (#00), as xpdf's C string
 * does. `out` has room for n + 1 bytes; returns the length, and the name is terminated. */
static size_t name_decode(const uint8_t *d, size_t n, char *out) {
    size_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        int c = d[i];
        if (c == '#' && i + 2 < n && hex_digit(d[i + 1]) >= 0 && hex_digit(d[i + 2]) >= 0) {
            c = hex_digit(d[i + 1]) * 16 + hex_digit(d[i + 2]);
            i += 2;
        }
        if (c == 0) {
            break;
        }
        out[k] = (char)c;
        k += 1;
    }
    out[k] = 0;
    return k;
}

/* The bytes of a literal string whose '(' has been read; *p is left after its ')'. The escapes of the PDF reference (\n \r \t \b \f
 * \( \) \\, one to three octal digits, a backslash before an end of line, which is dropped), and an end of line written as CR or
 * CR LF read as LF. Returns a terminated buffer of *len bytes. */
static char *literal_decode(const uint8_t *d, size_t n, size_t *p, size_t *len) {
    StrBuf b = {0};
    int depth = 1;
    while (*p < n) {
        int c = d[*p];
        *p += 1;
        if (c == '(') {
            depth += 1;
        } else if (c == ')') {
            depth -= 1;
            if (depth == 0) {
                break;
            }
        } else if (c == '\r') {
            if (*p < n && d[*p] == '\n') {
                *p += 1;
            }
            c = '\n';
        } else if (c == '\\') {
            if (*p >= n) {
                break;
            }
            int e = d[*p];
            *p += 1;
            if (e == 'n') {
                c = '\n';
            } else if (e == 'r') {
                c = '\r';
            } else if (e == 't') {
                c = '\t';
            } else if (e == 'b') {
                c = '\b';
            } else if (e == 'f') {
                c = '\f';
            } else if (e == '\r') {
                if (*p < n && d[*p] == '\n') {
                    *p += 1;
                }
                continue;
            } else if (e == '\n') {
                continue;
            } else if (e >= '0' && e <= '7') {
                c = e - '0';
                for (int k = 0; k < 2 && *p < n && d[*p] >= '0' && d[*p] <= '7'; ++k) {
                    c = c * 8 + (d[*p] - '0');
                    *p += 1;
                }
                c &= 0xFF;
            } else {
                c = e;                                        /* \( \) \\, and a backslash before any other character */
            }
        }
        strbuf_append(&b, (uint8_t)c);
    }
    strbuf_append(&b, 0);
    *len = b.length - 1;
    return (char *)b.data;
}

/* The bytes of a hexadecimal string: the digits between '<' and '>' (anything else is skipped), a last odd digit followed by 0.
 * `out` has room for n / 2 + 2 bytes; returns the length, and the bytes are terminated. */
static size_t hex_decode(const uint8_t *d, size_t n, char *out) {
    size_t k = 0;
    int high = -1;
    for (size_t i = 0; i < n; ++i) {
        int v = hex_digit(d[i]);
        if (v < 0) {
            continue;
        }
        if (high < 0) {
            high = v;
        } else {
            out[k] = (char)(high * 16 + v);
            k += 1;
            high = -1;
        }
    }
    if (high >= 0) {
        out[k] = (char)(high * 16);
        k += 1;
    }
    out[k] = 0;
    return k;
}

static Obj *parse_obj(Reader *r, const uint8_t *d, size_t n, size_t *p, int depth);

static void arr_push(Obj *o, Obj *item, const char *key) {
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 8;
        o->items = xrealloc(o->items, o->cap * sizeof *o->items);
        if (o->t == O_DICT) o->keys = xrealloc(o->keys, o->cap * sizeof *o->keys);
    }
    o->items[o->n] = item;
    if (o->t == O_DICT) { o->keys[o->n] = xstrdup(key); }
    ++o->n;
}

static Obj *dict_get(const Obj *d, const char *key) {
    if (!d || d->t != O_DICT) return NULL;
    for (size_t i = 0; i < d->n; ++i) if (!strcmp(d->keys[i], key)) return d->items[i];
    return NULL;
}

static Obj *parse_obj(Reader *r, const uint8_t *d, size_t n, size_t *p, int depth) {
    skip_ws(d, n, p);
    if (*p >= n || depth > 60) return NULL;
    int c = d[*p];
    if (c == '<' && *p + 1 < n && d[*p + 1] == '<') {
        *p += 2;
        Obj *o = obj_new(r, O_DICT);
        for (;;) {
            skip_ws(d, n, p);
            if (*p + 1 < n && d[*p] == '>' && d[*p + 1] == '>') { *p += 2; break; }
            Obj *k = parse_obj(r, d, n, p, depth + 1);
            if (!k || k->t != O_NAME) return NULL;
            Obj *v = parse_obj(r, d, n, p, depth + 1);
            if (!v) return NULL;
            arr_push(o, v, k->s);
        }
        return o;
    }
    if (c == '[') {
        ++*p;
        Obj *o = obj_new(r, O_ARR);
        for (;;) {
            skip_ws(d, n, p);
            if (*p >= n) return NULL;
            if (d[*p] == ']') { ++*p; break; }
            Obj *v = parse_obj(r, d, n, p, depth + 1);
            if (!v) return NULL;
            arr_push(o, v, NULL);
        }
        return o;
    }
    if (c == '/') {
        ++*p;
        size_t b = *p;
        while (*p < n && !is_ws(d[*p]) && !is_delim(d[*p])) {
            ++*p;
        }
        Obj *o = obj_new(r, O_NAME);
        o->s = xmalloc(*p - b + 1);
        o->slen = name_decode(d + b, *p - b, o->s);
        return o;
    }
    if (c == '(') {
        ++*p;
        Obj *o = obj_new(r, O_STR);
        o->s = literal_decode(d, n, p, &o->slen);
        return o;
    }
    if (c == '<') {
        ++*p;
        size_t b = *p;
        while (*p < n && d[*p] != '>') {
            ++*p;
        }
        Obj *o = obj_new(r, O_STR);
        o->s = xmalloc((*p - b) / 2 + 2);
        o->slen = hex_decode(d + b, *p - b, o->s);
        if (*p < n) {
            ++*p;                                             /* (the closing '>') */
        }
        return o;
    }
    if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') {
        size_t b = *p;
        bool real = (c == '.');                                 /* (".12" has no digit in front of its point) */
        ++*p;
        while (*p < n && ((d[*p] >= '0' && d[*p] <= '9') || d[*p] == '.')) { if (d[*p] == '.') real = true; ++*p; }
        char tmp[64];
        size_t len = *p - b < 63 ? *p - b : 63;
        memcpy(tmp, d + b, len);
        tmp[len] = 0;
        Obj *o = obj_new(r, real ? O_REAL : O_INT);
        o->v = atof(tmp);
        if (!real && tmp[0] != '-' && tmp[0] != '+') {
            /* "n g R"? */
            size_t q = *p;
            skip_ws(d, n, &q);
            size_t b2 = q;
            while (q < n && d[q] >= '0' && d[q] <= '9') ++q;
            if (q > b2 && q - b2 < 6) {
                size_t q2 = q;
                skip_ws(d, n, &q2);
                if (q2 < n && d[q2] == 'R' && (q2 + 1 >= n || is_ws(d[q2 + 1]) || is_delim(d[q2 + 1]))) {
                    o->t = O_REF;
                    *p = q2 + 1;
                }
            }
        }
        return o;
    }
    size_t b = *p;
    while (*p < n && !is_ws(d[*p]) && !is_delim(d[*p])) ++*p;
    if (*p == b) { ++*p; return NULL; }
    if (*p - b == 4 && !memcmp(d + b, "true", 4)) { Obj *o = obj_new(r, O_BOOL); o->v = 1; return o; }
    if (*p - b == 5 && !memcmp(d + b, "false", 5)) { Obj *o = obj_new(r, O_BOOL); o->v = 0; return o; }
    return obj_new(r, O_NULL);
}

static bool inflate_buf(const uint8_t *in, size_t n, uint8_t **out, size_t *olen) {
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit(&z) != Z_OK) return false;
    size_t cap = n * 4 + 1024, len = 0;
    uint8_t *buf = xmalloc(cap);
    z.next_in = (Bytef *)in; z.avail_in = (uInt)n;
    int rc;
    do {
        if (len == cap) { cap *= 2; buf = xrealloc(buf, cap); }
        z.next_out = buf + len; z.avail_out = (uInt)(cap - len);
        rc = inflate(&z, Z_NO_FLUSH);
        len = cap - z.avail_out;
    } while (rc == Z_OK);
    inflateEnd(&z);
    if (rc != Z_STREAM_END) { free(buf); return false; }
    *out = buf; *olen = len;
    return true;
}

static double num_of(const Obj *o) { return o && (o->t == O_INT || o->t == O_REAL) ? o->v : 0; }

/* The decoded bytes of a stream: Flate with a predictor, or nothing else. */
static bool stream_decode(Reader *r, const Obj *dict, uint8_t **out, size_t *olen) {
    const uint8_t *raw = r->d + dict->soff;
    size_t rawlen = dict->slen_raw;
    const Obj *f = dict_get(dict, "Filter"), *parms = dict_get(dict, "DecodeParms");
    if (f && f->t == O_ARR) { if (f->n == 0) f = NULL; else { if (f->n > 1) return false; f = f->items[0]; if (parms && parms->t == O_ARR) parms = parms->n ? parms->items[0] : NULL; } }
    if (!f) { *out = xmalloc(rawlen + 1); memcpy(*out, raw, rawlen); *olen = rawlen; return true; }
    if (f->t != O_NAME || strcmp(f->s, "FlateDecode")) return false;
    uint8_t *data;
    size_t len;
    if (!inflate_buf(raw, rawlen, &data, &len)) return false;
    int pred = (int)num_of(dict_get(parms, "Predictor"));
    if (pred >= 10) {
        int colors = dict_get(parms, "Colors") ? (int)num_of(dict_get(parms, "Colors")) : 1;
        int bpc = dict_get(parms, "BitsPerComponent") ? (int)num_of(dict_get(parms, "BitsPerComponent")) : 8;
        int cols = dict_get(parms, "Columns") ? (int)num_of(dict_get(parms, "Columns")) : 1;
        size_t stride = ((size_t)cols * (size_t)colors * (size_t)bpc + 7) / 8, bpp = ((size_t)colors * (size_t)bpc + 7) / 8;
        size_t rows = len / (stride + 1);
        uint8_t *res = xmalloc(rows * stride + 1);
        for (size_t y = 0; y < rows; ++y) {
            const uint8_t *src = data + y * (stride + 1) + 1;
            uint8_t *dst = res + y * stride, *up = y ? dst - stride : NULL;
            int ft = data[y * (stride + 1)];
            for (size_t x = 0; x < stride; ++x) {
                int a = x >= bpp ? dst[x - bpp] : 0, b = up ? up[x] : 0, c = (up && x >= bpp) ? up[x - bpp] : 0, v = src[x];
                switch (ft) {
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: { int pa = abs(b - c), pb = abs(a - c), pc = abs(a + b - 2 * c); v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c); break; }
                default: break;
                }
                dst[x] = (uint8_t)v;
            }
        }
        free(data);
        data = res; len = rows * stride;
    } else if (pred > 1) { free(data); return false; }
    *out = data; *olen = len;
    return true;
}

/* The object with number n, parsed (the dictionary of a stream carries the place of the stream). */
static Obj *read_indirect_object(Reader *r, long n) {
    if (n <= 0 || (size_t)n >= r->nx) return NULL;
    if (r->cache[n]) return r->cache[n];
    XEnt *e = &r->x[n];
    Obj *o = NULL;
    if (e->type == 1) {
        size_t p = (size_t)e->a;
        if (p >= r->n) return NULL;
        Obj *num = parse_obj(r, r->d, r->n, &p, 0), *gen = parse_obj(r, r->d, r->n, &p, 0);
        skip_ws(r->d, r->n, &p);
        if (!num || !gen || p + 3 > r->n || memcmp(r->d + p, "obj", 3)) return NULL;
        p += 3;
        o = parse_obj(r, r->d, r->n, &p, 0);
        if (o && o->t == O_DICT) {
            skip_ws(r->d, r->n, &p);
            if (p + 6 <= r->n && !memcmp(r->d + p, "stream", 6)) {
                p += 6;
                if (p < r->n && r->d[p] == '\r') ++p;
                if (p < r->n && r->d[p] == '\n') ++p;
                o->stream = true;
                o->soff = p;
                Obj *len = dict_get(o, "Length");
                if (len && len->t == O_REF) { Obj *l2 = read_indirect_object(r, (long)len->v); len = l2; }
                size_t l = (size_t)num_of(len);
                if (!len || p + l > r->n) {                      /* a Length that is wrong: look for endstream */
                    const uint8_t *q = NULL;
                    for (size_t i = p; i + 9 <= r->n && !q; ++i) if (!memcmp(r->d + i, "endstream", 9)) q = r->d + i;
                    l = q ? (size_t)(q - (r->d + p)) : 0;
                    while (l && (r->d[p + l - 1] == '\n' || r->d[p + l - 1] == '\r')) --l;
                }
                o->slen_raw = l;
            }
        }
    } else if (e->type == 2) {
        if (r->os.stm != e->a) {
            free(r->os.data);
            r->os.data = NULL;
            r->os.stm = 0;
            Obj *so = read_indirect_object(r, e->a);
            if (!so || !so->stream || !stream_decode(r, so, &r->os.data, &r->os.len)) return NULL;
            r->os.stm = e->a;
            r->os.first = (long)num_of(dict_get(so, "First"));
            r->os.count = (long)num_of(dict_get(so, "N"));
        }
        size_t hp = 0;
        long off = -1;
        for (long i = 0; i < r->os.count; ++i) {
            Obj *on = parse_obj(r, r->os.data, r->os.len, &hp, 0), *oo = parse_obj(r, r->os.data, r->os.len, &hp, 0);
            if (!on || !oo) return NULL;
            if ((long)on->v == n) { off = (long)oo->v; break; }
        }
        if (off < 0) return NULL;
        size_t p = (size_t)(r->os.first + off);
        o = parse_obj(r, r->os.data, r->os.len, &p, 0);
    }
    r->cache[n] = o;
    return o;
}

static Obj *resolve(Reader *r, Obj *o) {
    for (int i = 0; o && o->t == O_REF && i < 20; ++i) o = read_indirect_object(r, (long)o->v);
    return o;
}

/* the cross-reference data: tables and streams, newest first */
static bool xref_section(Reader *r, size_t pos, int depth);

static void x_set(Reader *r, long n, int type, long a, long b) {
    if (n < 0 || n > 4000000) return;
    if ((size_t)n >= r->nx) {
        size_t nn = (size_t)n + 1024;
        r->x = xrealloc(r->x, nn * sizeof *r->x);
        memset(r->x + r->nx, 0, (nn - r->nx) * sizeof *r->x);
        r->nx = nn;
    }
    if (r->x[n].type == 0 && type) { r->x[n].type = type; r->x[n].a = a; r->x[n].b = b; }
}

static bool xref_section(Reader *r, size_t pos, int depth) {
    if (depth > 50 || pos >= r->n) return false;
    size_t p = pos;
    skip_ws(r->d, r->n, &p);
    if (p + 4 <= r->n && !memcmp(r->d + p, "xref", 4)) {
        p += 4;
        for (;;) {
            skip_ws(r->d, r->n, &p);
            if (p + 7 <= r->n && !memcmp(r->d + p, "trailer", 7)) { p += 7; break; }
            Obj *first = parse_obj(r, r->d, r->n, &p, 0), *count = parse_obj(r, r->d, r->n, &p, 0);
            if (!first || !count) return false;
            for (long i = 0; i < (long)count->v; ++i) {
                Obj *off = parse_obj(r, r->d, r->n, &p, 0), *gen = parse_obj(r, r->d, r->n, &p, 0);
                skip_ws(r->d, r->n, &p);
                if (!off || !gen || p >= r->n) return false;
                char kind = (char)r->d[p++];
                if (kind == 'n') x_set(r, (long)first->v + i, 1, (long)off->v, (long)gen->v);
                else x_set(r, (long)first->v + i, -1, 0, 0);          /* free: recorded so that an older section does not bring it back */
            }
        }
        Obj *tr = parse_obj(r, r->d, r->n, &p, 0);
        if (!tr || tr->t != O_DICT) return false;
        if (!r->trailer) r->trailer = tr;
        Obj *xs = dict_get(tr, "XRefStm");
        if (xs) xref_section(r, (size_t)xs->v, depth + 1);
        Obj *prev = dict_get(tr, "Prev");
        if (prev) return xref_section(r, (size_t)prev->v, depth + 1);
        return true;
    }
    /* a cross-reference stream: "n g obj << ... >> stream" */
    Obj *num = parse_obj(r, r->d, r->n, &p, 0), *gen = parse_obj(r, r->d, r->n, &p, 0);
    skip_ws(r->d, r->n, &p);
    if (!num || !gen || p + 3 > r->n || memcmp(r->d + p, "obj", 3)) return false;
    p += 3;
    Obj *o = parse_obj(r, r->d, r->n, &p, 0);
    if (!o || o->t != O_DICT) return false;
    skip_ws(r->d, r->n, &p);
    if (p + 6 > r->n || memcmp(r->d + p, "stream", 6)) return false;
    p += 6;
    if (p < r->n && r->d[p] == '\r') ++p;
    if (p < r->n && r->d[p] == '\n') ++p;
    o->stream = true; o->soff = p;
    o->slen_raw = (size_t)num_of(dict_get(o, "Length"));
    uint8_t *data;
    size_t len;
    if (!stream_decode(r, o, &data, &len)) return false;
    Obj *w = dict_get(o, "W"), *idx = dict_get(o, "Index"), *size = dict_get(o, "Size");
    if (!w || w->t != O_ARR || w->n < 3) { free(data); return false; }
    int w0 = (int)w->items[0]->v, w1 = (int)w->items[1]->v, w2 = (int)w->items[2]->v;
    long ranges[2 * 64];
    size_t nr = 0;
    if (idx && idx->t == O_ARR) for (size_t i = 0; i + 1 < idx->n && nr < 64; i += 2) { ranges[2 * nr] = (long)idx->items[i]->v; ranges[2 * nr + 1] = (long)idx->items[i + 1]->v; ++nr; }
    else { ranges[0] = 0; ranges[1] = (long)num_of(size); nr = 1; }
    size_t at = 0, rec = (size_t)(w0 + w1 + w2);
    for (size_t k = 0; k < nr; ++k)
        for (long i = 0; i < ranges[2 * k + 1] && at + rec <= len; ++i, at += rec) {
            long f[3] = {w0 ? 0 : 1, 0, 0};
            size_t q = at;
            for (int c = 0; c < 3; ++c) {
                int wc = c == 0 ? w0 : c == 1 ? w1 : w2;
                if (!wc) continue;
                long v = 0;
                for (int b = 0; b < wc; ++b) v = v * 256 + data[q++];
                f[c] = v;
            }
            x_set(r, ranges[2 * k] + i, f[0] == 1 ? 1 : f[0] == 2 ? 2 : -1, f[1], f[2]);
        }
    free(data);
    if (!r->trailer) r->trailer = o;
    Obj *prev = dict_get(o, "Prev");
    if (prev) return xref_section(r, (size_t)prev->v, depth + 1);
    return true;
}

static bool reader_open(Reader *r, const uint8_t *d, size_t n) {
    memset(r, 0, sizeof *r);
    r->d = d; r->n = n;
    size_t tail = n > 2048 ? n - 2048 : 0;
    const uint8_t *q = NULL;
    for (size_t i = n >= 9 ? n - 9 : 0; i > tail; --i) if (!memcmp(d + i, "startxref", 9)) { q = d + i; break; }
    if (!q) { snprintf(r->err, sizeof r->err, "cannot find the cross-reference table"); return false; }
    size_t p = (size_t)(q - d) + 9;
    Obj *off = parse_obj(r, d, n, &p, 0);
    if (!off || !xref_section(r, (size_t)off->v, 0)) { snprintf(r->err, sizeof r->err, "cannot read the cross-reference table"); return false; }
    r->cache = xcalloc(r->nx + 1, sizeof *r->cache);
    if (dict_get(r->trailer, "Encrypt")) { snprintf(r->err, sizeof r->err, "encrypted PDF files are not read"); return false; }
    return true;
}

/* ---- writing objects out as text with markers ---- */

/* The objects to copy, in the order they were first referred to: orig[i] is the number in the file of the object with local
 * number i + 1. `slots` is an open-addressing table (a power of two, at most half full) from the number in the file to the local
 * number, so that a page referring to tens of thousands of objects is copied in linear time. */
typedef struct {
    long *orig;
    size_t n, cap;
    long *slots;
    size_t nslots;
} Queue;

static size_t queue_slot(const Queue *q, long orig) {
    size_t mask = q->nslots - 1;
    size_t i = ((size_t)orig * 0x9E3779B97F4A7C15ull) & mask;
    for (;;) {
        long local = q->slots[i];
        if (local == 0 || q->orig[local - 1] == orig) {
            return i;
        }
        i = (i + 1) & mask;
    }
}

static long local_number(Queue *q, long orig) {
    if (q->nslots == 0 || (q->n + 1) * 2 > q->nslots) {
        size_t grown = 64;
        if (q->nslots > 0) {
            grown = q->nslots * 2;
        }
        free(q->slots);
        q->slots = xcalloc(grown, sizeof *q->slots);
        q->nslots = grown;
        for (size_t k = 0; k < q->n; ++k) {
            q->slots[queue_slot(q, q->orig[k])] = (long)k + 1;
        }
    }
    size_t i = queue_slot(q, orig);
    if (q->slots[i] != 0) {
        return q->slots[i];
    }
    q->orig = xgrow(q->orig, &q->cap, q->n + 1, sizeof *q->orig, 32);
    q->orig[q->n] = orig;
    q->n += 1;
    q->slots[i] = (long)q->n;
    return (long)q->n;
}

static void queue_free(Queue *q) {
    free(q->orig);
    free(q->slots);
}

static void put_text(StrBuf *b, const char *t) { strbuf_append_text(b, t); }

/* A name as pdfTeX's copyName writes it: letters, digits and _ . - + as they are, every other byte as #XX. */
static void put_name(StrBuf *b, const char *s, size_t n) {
    strbuf_append(b, '/');
    for (size_t i = 0; i < n; ++i) {
        int c = (uint8_t)s[i];
        bool plain = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '.' || c == '-' ||
                     c == '+';
        if (plain) {
            strbuf_append(b, (uint8_t)c);
        } else {
            strbuf_printf(b, "#%.2X", c);
        }
    }
}

/* A string as pdfTeX's copyObject writes it: a literal string with ( ) \ escaped and the bytes below 0x20 and above 0x7F as octal
 * escapes, or a hexadecimal string when it holds a NUL byte. The text written never holds a byte below 0x20 but the newline of no
 * escape, so the markers \001 and \002 of references cannot appear in it. */
static void put_string(StrBuf *b, const char *s, size_t n) {
    if (memchr(s, 0, n) != NULL) {
        strbuf_append(b, '<');
        for (size_t i = 0; i < n; ++i) {
            strbuf_printf(b, "%.2x", (uint8_t)s[i]);
        }
        strbuf_append(b, '>');
        return;
    }
    strbuf_append(b, '(');
    for (size_t i = 0; i < n; ++i) {
        int c = (uint8_t)s[i];
        if (c == '(' || c == ')' || c == '\\') {
            strbuf_append(b, '\\');
            strbuf_append(b, (uint8_t)c);
        } else if (c < 0x20 || c > 0x7F) {
            strbuf_printf(b, "\\%03o", c);
        } else {
            strbuf_append(b, (uint8_t)c);
        }
    }
    strbuf_append(b, ')');
}

/* A real as pdfTeX's convertNumToPDF writes it: six decimals, rounded half up in magnitude, without trailing zeros; 0 below 0.5e-6. */
static void put_real(StrBuf *b, double v) {
    if (fabs(v) < 0.5e-6) {
        put_text(b, "0");
        return;
    }
    if (v < 0) {
        strbuf_append(b, '-');
        v = -v;
    }
    v += 0.5e-6;
    long long whole = (long long)floor(v);
    v -= whole;
    int frac = (int)floor(v * 1e6);
    strbuf_printf(b, "%lld", whole);
    if (frac == 0) {
        return;
    }
    char digits[8];
    snprintf(digits, sizeof digits, "%06d", frac);
    size_t n = 6;
    while (n > 0 && digits[n - 1] == '0') {
        n -= 1;
    }
    digits[n] = 0;
    strbuf_append(b, '.');
    put_text(b, digits);
}

static void write_value(Reader *r, StrBuf *b, const Obj *o, Queue *q, bool skip_length) {
    char tmp[64];
    if (!o) { put_text(b, "null"); return; }
    switch (o->t) {
    case O_NULL: put_text(b, "null"); break;
    case O_BOOL: put_text(b, o->v ? "true" : "false"); break;
    case O_INT: snprintf(tmp, sizeof tmp, "%ld", (long)o->v); put_text(b, tmp); break;
    case O_REAL: put_real(b, o->v); break;
    case O_NAME: put_name(b, o->s, o->slen); break;
    case O_STR: put_string(b, o->s, o->slen); break;
    case O_ARR:
        put_text(b, "[");
        for (size_t i = 0; i < o->n; ++i) { if (i) strbuf_append(b, ' '); write_value(r, b, o->items[i], q, false); }
        put_text(b, "]");
        break;
    case O_DICT:
        put_text(b, "<<");
        for (size_t i = 0; i < o->n; ++i) {
            if (skip_length && !strcmp(o->keys[i], "Length")) continue;
            put_name(b, o->keys[i], strlen(o->keys[i]));
            strbuf_append(b, ' ');
            write_value(r, b, o->items[i], q, false);
            strbuf_append(b, ' ');
        }
        put_text(b, ">>");
        break;
    case O_REF: snprintf(tmp, sizeof tmp, "\001%ld\002 0 R", local_number(q, (long)o->v)); put_text(b, tmp); break;
    }
}

static bool box_of(Reader *r, Obj *page_inh[4], const char *key, double out[4]) {
    (void)page_inh;
    (void)r; (void)key; (void)out;
    return false;
}

/* Inherited attributes: the page's own, then those of its ancestors. */
static Obj *inherited(Reader *r, Obj *page, const char *key) {
    for (int i = 0; page && i < 32; ++i) {
        Obj *v = dict_get(page, key);
        if (v) return resolve(r, v);
        page = resolve(r, dict_get(page, "Parent"));
    }
    return NULL;
}

static Obj *nth_page(Reader *r, Obj *node, long *k, int depth) {
    node = resolve(r, node);
    if (!node || depth > 60) return NULL;
    Obj *kids = resolve(r, dict_get(node, "Kids"));
    if (!kids || kids->t != O_ARR) { if (--*k == 0) return node; return NULL; }
    for (size_t i = 0; i < kids->n; ++i) {
        Obj *kid = resolve(r, kids->items[i]);
        Obj *cnt = kid ? dict_get(kid, "Count") : NULL;
        Obj *sub = kid ? resolve(r, dict_get(kid, "Kids")) : NULL;
        if (sub && cnt) {
            long c = (long)num_of(resolve(r, cnt));
            if (*k > c) { *k -= c; continue; }
        }
        Obj *found = nth_page(r, kids->items[i], k, depth + 1);
        if (found) return found;
    }
    return NULL;
}

static bool get_box(Reader *r, Obj *page, const char *key, double b[4]) {
    Obj *a = inherited(r, page, key);
    if (!a || a->t != O_ARR || a->n < 4) return false;
    double v[4];
    for (int i = 0; i < 4; ++i) v[i] = num_of(resolve(r, a->items[i]));
    b[0] = fmin(v[0], v[2]); b[1] = fmin(v[1], v[3]); b[2] = fmax(v[0], v[2]); b[3] = fmax(v[1], v[3]);
    return true;
}

/* A box of the page itself, not inherited (the bleed, trim and art boxes). */
static bool own_box(Reader *r, Obj *page, const char *key, double b[4]) {
    Obj *a = resolve(r, dict_get(page, key));
    if (a == NULL || a->t != O_ARR || a->n < 4) {
        return false;
    }
    double v[4];
    for (int i = 0; i < 4; ++i) {
        v[i] = num_of(resolve(r, a->items[i]));
    }
    b[0] = fmin(v[0], v[2]);
    b[1] = fmin(v[1], v[3]);
    b[2] = fmax(v[0], v[2]);
    b[3] = fmax(v[1], v[3]);
    return true;
}

/* ---- the fonts pdfTeX replaces (copyFont) ----
 * A font of the page's /Resources /Font that is a reference to a /Type1 font with a /BaseFont and a /FontDescriptor reference whose
 * descriptor has a /FontFile, or a /FontFile3 of subtype /Type1C, is replaced by pdfTeX when its map has a font file for the
 * PostScript name (lookup_fontmap). Whether it does is the writer's to decide (pdfout.c, figure fonts), as it decides the fonts of
 * the pages: the import copies every object, and records for each such font what the replacement needs (Image.figure_fonts):
 *
 *   u32 count, then for each font:
 *     u32 the local number of the font dictionary, u32 that of its descriptor,
 *     u32 length + bytes: the /BaseFont,
 *     u8 1 when the descriptor has a /CharSet string, u32 length + bytes: the string,
 *     u32 the number of codes of the encoding xpdf gives the font, then for each u8 code, u32 length + bytes: the glyph name,
 *     u32 length + bytes: the dictionary's entries but /FontDescriptor, /BaseFont and /Encoding, with markers, after "<<".
 *
 * A font whose encoding NuTeX cannot work out as xpdf does (DEVIATIONS.md) is left out: it is copied as it is. */

static void record_u32(StrBuf *b, size_t n) {
    uint32_t v = (uint32_t)n;
    for (int k = 0; k < 4; ++k) {
        strbuf_append(b, (uint8_t)(v >> (8 * k)));
    }
}

static void record_bytes(StrBuf *b, const void *data, size_t n) {
    record_u32(b, n);
    strbuf_append_bytes(b, data, n);
}

/* The local number of an object already queued, or 0. */
static long queue_find(const Queue *q, long orig) {
    if (q->nslots == 0) {
        return 0;
    }
    return q->slots[queue_slot(q, orig)];
}

/* xpdf's Gfx8BitFont encoding of the font: the base encoding its /Encoding names, else the embedded program's, else the standard
 * one; then its /Differences. False when NuTeX cannot tell (an expert encoding, a font file it cannot decode). */
static bool figure_encoding(Reader *r, const Obj *font, const Obj *font_file, bool type1c, char *names[256]) {
    for (int c = 0; c < 256; ++c) {
        names[c] = NULL;
    }
    const Obj *encoding = resolve(r, dict_get(font, "Encoding"));
    const Obj *base_name = NULL;
    if (encoding != NULL && encoding->t == O_DICT) {
        base_name = resolve(r, dict_get(encoding, "BaseEncoding"));
    } else if (encoding != NULL && encoding->t == O_NAME) {
        base_name = encoding;
    }
    bool have_base = false;
    FigBase base = FIG_BASE_STANDARD;
    if (base_name != NULL && base_name->t == O_NAME) {
        if (strcmp(base_name->s, "MacRomanEncoding") == 0) {
            have_base = true;
            base = FIG_BASE_MACROMAN;
        } else if (strcmp(base_name->s, "WinAnsiEncoding") == 0) {
            have_base = true;
            base = FIG_BASE_WINANSI;
        } else if (strcmp(base_name->s, "MacExpertEncoding") == 0) {
            return false;
        }
    }
    if (have_base) {
        for (int c = 0; c < 256; ++c) {
            const char *name = figfont_base_name(base, c);
            if (name != NULL) {
                names[c] = xstrdup(name);
            }
        }
    } else {
        uint8_t *program = NULL;
        size_t length = 0;
        if (!stream_decode(r, font_file, &program, &length)) {
            return false;
        }
        bool from_file = false;
        if (type1c) {
            FigCff got = figfont_cff_encoding(program, length, names);
            if (got == FIG_CFF_UNSUPPORTED) {
                free(program);
                return false;
            }
            if (got == FIG_CFF_OK) {
                from_file = true;
                /* (xpdf fills the gaps of a CFF program's encoding from the standard one, for `seac`) */
                for (int c = 0; c < 256; ++c) {
                    const char *name = figfont_base_name(FIG_BASE_STANDARD, c);
                    if (names[c] == NULL && name != NULL) {
                        names[c] = xstrdup(name);
                    }
                }
            }
        } else {
            from_file = figfont_type1_encoding(program, length, names);
        }
        free(program);
        if (!from_file) {
            for (int c = 0; c < 256; ++c) {
                const char *name = figfont_base_name(FIG_BASE_STANDARD, c);
                if (name != NULL) {
                    names[c] = xstrdup(name);
                }
            }
        }
    }
    if (encoding != NULL && encoding->t == O_DICT) {
        const Obj *differences = resolve(r, dict_get(encoding, "Differences"));
        if (differences != NULL && differences->t == O_ARR) {
            long code = 0;
            for (size_t i = 0; i < differences->n; ++i) {
                const Obj *item = resolve(r, differences->items[i]);
                if (item == NULL) {
                    continue;
                }
                if (item->t == O_INT) {
                    code = (long)item->v;
                } else if (item->t == O_NAME) {
                    if (code >= 0 && code < 256) {
                        free(names[code]);
                        names[code] = xmalloc(item->slen + 1);
                        memcpy(names[code], item->s, item->slen);
                        names[code][item->slen] = 0;
                    }
                    code += 1;
                }
            }
        }
    }
    return true;
}

/* A font of the page's resources that copyFont would replace if the map names its program: its record (above). */
static void figure_font(Reader *r, const Obj *ref, Queue *q, StrBuf *records, size_t *count, long *done, size_t ndone_cap, size_t *ndone) {
    long orig = (long)ref->v;
    for (size_t k = 0; k < *ndone; ++k) {
        if (done[k] == orig) {
            return;                                     /* (the same font under two names) */
        }
    }
    const Obj *font = resolve(r, (Obj *)ref);
    if (font == NULL || font->t != O_DICT) {
        return;
    }
    const Obj *subtype = resolve(r, dict_get(font, "Subtype"));
    const Obj *base_font = resolve(r, dict_get(font, "BaseFont"));
    const Obj *descriptor_ref = dict_get(font, "FontDescriptor");
    if (subtype == NULL || subtype->t != O_NAME || strcmp(subtype->s, "Type1") != 0) {
        return;
    }
    if (base_font == NULL || base_font->t != O_NAME || descriptor_ref == NULL || descriptor_ref->t != O_REF) {
        return;
    }
    const Obj *descriptor = resolve(r, (Obj *)descriptor_ref);
    if (descriptor == NULL || descriptor->t != O_DICT) {
        return;
    }
    const Obj *font_file = resolve(r, dict_get(descriptor, "FontFile"));
    bool type1c = false;
    if (font_file == NULL || font_file->t != O_DICT || !font_file->stream) {
        font_file = resolve(r, dict_get(descriptor, "FontFile3"));
        if (font_file == NULL || font_file->t != O_DICT || !font_file->stream) {
            return;
        }
        const Obj *file_subtype = resolve(r, dict_get(font_file, "Subtype"));
        if (file_subtype == NULL || file_subtype->t != O_NAME || strcmp(file_subtype->s, "Type1C") != 0) {
            return;
        }
        type1c = true;
    }
    long font_local = queue_find(q, orig);
    long descriptor_local = queue_find(q, (long)descriptor_ref->v);
    if (font_local == 0 || descriptor_local == 0) {
        return;                                         /* (not reached: the resources and the font's dictionary were copied) */
    }
    char *names[256];
    if (!figure_encoding(r, font, font_file, type1c, names)) {
        return;
    }
    if (*ndone < ndone_cap) {
        done[*ndone] = orig;
        *ndone += 1;
    }
    record_u32(records, (size_t)font_local);
    record_u32(records, (size_t)descriptor_local);
    record_bytes(records, base_font->s, base_font->slen);
    const Obj *charset = resolve(r, dict_get(descriptor, "CharSet"));
    if (charset != NULL && charset->t == O_STR) {
        strbuf_append(records, 1);
        record_bytes(records, charset->s, charset->slen);
    } else {
        strbuf_append(records, 0);
        record_bytes(records, "", 0);
    }
    size_t codes = 0;
    for (int c = 0; c < 256; ++c) {
        if (names[c] != NULL) {
            codes += 1;
        }
    }
    record_u32(records, codes);
    for (int c = 0; c < 256; ++c) {
        if (names[c] != NULL) {
            strbuf_append(records, (uint8_t)c);
            record_bytes(records, names[c], strlen(names[c]));
        }
    }
    figfont_names_free(names);
    /* pdfTeX's copyFontDict leaves out the keys that begin with these names */
    StrBuf body = {0};
    for (size_t i = 0; i < font->n; ++i) {
        const char *key = font->keys[i];
        if (strncmp(key, "FontDescriptor", 14) == 0 || strncmp(key, "BaseFont", 8) == 0 || strncmp(key, "Encoding", 8) == 0) {
            continue;
        }
        put_name(&body, key, strlen(key));
        strbuf_append(&body, ' ');
        write_value(r, &body, font->items[i], q, false);
        strbuf_append(&body, '\n');
    }
    record_bytes(records, body.data, body.length);
    strbuf_free(&body);
    *count += 1;
}

static void figure_fonts(Reader *r, const Obj *res, Queue *q, Image *img) {
    const Obj *fonts = resolve(r, dict_get(res, "Font"));
    if (fonts == NULL || fonts->t != O_DICT || fonts->n == 0) {
        return;
    }
    StrBuf records = {0};
    size_t count = 0;
    long *done = xcalloc(fonts->n + 1, sizeof *done);
    size_t ndone = 0;
    for (size_t i = 0; i < fonts->n; ++i) {
        const Obj *value = fonts->items[i];
        if (value != NULL && value->t == O_REF) {
            figure_font(r, value, q, &records, &count, done, fonts->n, &ndone);
        }
    }
    free(done);
    if (count > 0) {
        record_u32(&img->figure_fonts, count);
        strbuf_append_bytes(&img->figure_fonts, records.data, records.length);
    }
    strbuf_free(&records);
}

/* A number of the form's /BBox or /Matrix as pdfTeX's write_epdf writes it: "%.8f", then stripzeros (no trailing zeros, no
 * trailing point). */
static void num_text(StrBuf *b, double v) {
    char t[400];
    snprintf(t, sizeof t, "%.8f", v);
    size_t n = strlen(t);
    while (n > 1 && t[n - 1] == '0') --n;
    if (t[n - 1] == '.') --n;
    t[n] = 0;
    put_text(b, t);
}

/* ---- what pdfTeX's writing of the page takes of the object numbers ----
 * pdfTeX (pdftoepdf.cc, write_epdf) copies more of the page than the form needs here: the document's /Info (as /PTEX.InfoDict), the
 * page's /LastModified, /Metadata, /PieceInfo and /SeparationInfo, its /Group, the /Length of each stream as it is (an object of its
 * own when it is one), and it replaces a Type 1 font of the page's /Font resources whose PostScript name the font map gives with a
 * font file (copyFont): the font's dictionary is copied with a new /FontDescriptor (one per font file, slant and extend: font_keys),
 * /BaseFont and /Encoding (an object written at once), and the original descriptor is not copied. Each object copied takes a number,
 * and the dictionaries go into object streams. The objects are listed here (Image.pdf_objects) as pdfTeX finds them: those the page refers
 * to directly, then the objects they refer to, in turn; what of them is new when the image is written is counted then (pdfext.c). */
enum { WALK_OTHER = 0, WALK_FONT = 1 };
typedef struct {
    Reader *r;
    uint8_t *seen;              /* per object number of the file: 1 once it is in the list */
    long *list;
    uint8_t *kind;
    size_t n, cap;
} Walk;

static void walk_add(Walk *w, long num, int kind) {
    if (num <= 0 || (size_t)num >= w->r->nx) {
        return;                 /* (a reference to no object: pdfTeX stops with an error, which the reading here does not make) */
    }
    if (num >= (1l << 30)) {
        return;                 /* (no file has so many objects: a number of Image.copied has 30 bits) */
    }
    if (w->seen[num] != 0) {
        return;
    }
    w->seen[num] = 1;
    if (w->n + 1 > w->cap) {
        size_t cap = w->cap;
        w->list = xgrow(w->list, &cap, w->n + 1, sizeof *w->list, 64);
        w->kind = xgrow(w->kind, &w->cap, w->n + 1, sizeof *w->kind, 64);
    }
    w->list[w->n] = num;
    w->kind[w->n] = (uint8_t)kind;
    w->n += 1;
}

/* pdfTeX's copyObject: the references in a value (not followed: the objects are copied from the list). */
static void walk_value(Walk *w, const Obj *o, int depth) {
    if (o == NULL || depth > 64) {
        return;
    }
    switch (o->t) {
    case O_REF:
        walk_add(w, (long)o->v, WALK_OTHER);
        return;
    case O_ARR:
    case O_DICT:
        for (size_t i = 0; i < o->n; ++i) {
            walk_value(w, o->items[i], depth + 1);
        }
        return;
    case O_NULL:
    case O_BOOL:
    case O_INT:
    case O_REAL:
    case O_NAME:
    case O_STR:
        return;
    }
}

static bool name_is(const Obj *o, const char *name) {
    return o != NULL && o->t == O_NAME && o->slen == strlen(name) && memcmp(o->s, name, o->slen) == 0;
}

/* pdfTeX's copyFont for the reference `ref` in the /Font resources. */
static void walk_font(TexState *s, Walk *w, Obj *ref, Image *img) {
    long num = (long)ref->v;
    if (num <= 0 || (size_t)num >= w->r->nx || w->seen[num] != 0) {
        return;
    }
    Obj *font = resolve(w->r, ref);
    if (font == NULL || font->t != O_DICT) {
        walk_add(w, num, WALK_OTHER);
        return;
    }
    Obj *descriptor_ref = dict_get(font, "FontDescriptor");
    Obj *base = resolve(w->r, dict_get(font, "BaseFont"));
    bool type1 = name_is(resolve(w->r, dict_get(font, "Subtype")), "Type1") && base != NULL && base->t == O_NAME &&
                 descriptor_ref != NULL && descriptor_ref->t == O_REF;
    Obj *descriptor = NULL;
    if (type1) {
        descriptor = resolve(w->r, descriptor_ref);
    }
    bool program = false;
    if (descriptor != NULL && descriptor->t == O_DICT) {
        Obj *file = resolve(w->r, dict_get(descriptor, "FontFile"));
        Obj *file3 = resolve(w->r, dict_get(descriptor, "FontFile3"));
        if (file != NULL && file->stream) {
            program = true;
        } else if (file3 != NULL && file3->stream && name_is(resolve(w->r, dict_get(file3, "Subtype")), "Type1C")) {
            program = true;
        }
    }
    char key[512];
    if (!program || !pdf_font_replacement(s, base->s, base->slen, key, sizeof key)) {
        walk_add(w, num, WALK_OTHER);
        return;
    }
    walk_add(w, num, WALK_FONT);
    long descriptor_num = (long)descriptor_ref->v;
    if (descriptor_num > 0 && (size_t)descriptor_num < w->r->nx) {
        w->seen[descriptor_num] = 1;            /* (written with the replacing font's descriptor: not copied, no number of its own) */
    }
    strbuf_append_text(&img->font_keys, key);
    strbuf_append(&img->font_keys, '\n');
}

static void walk_page(TexState *s, Reader *r, Obj *pg, Obj *contents, Obj *res, Image *img) {
    Walk w;
    memset(&w, 0, sizeof w);
    w.r = r;
    w.seen = xcalloc(r->nx + 1, 1);
    if (((long)cell_get(s, CELL(REGION_INT, INT_PDFSUPPRESSPTEXINFO)) & 8) == 0) {
        Obj *info = dict_get(r->trailer, "Info");
        if (info != NULL && info->t == O_REF) {
            walk_add(&w, (long)info->v, WALK_OTHER);
        }
    }
    static const char *const page_keys[] = {"LastModified", "Metadata", "PieceInfo", "SeparationInfo"};
    for (size_t i = 0; i < sizeof page_keys / sizeof page_keys[0]; ++i) {
        walk_value(&w, dict_get(pg, page_keys[i]), 0);
    }
    Obj *group = dict_get(pg, "Group");
    if (group != NULL && group->t != O_NULL) {
        img->group_ref = group->t == O_REF;
        if (group->t == O_REF) {
            img->group_obj = (long)group->v;
        }
        walk_value(&w, resolve(r, group), 0);
    }
    if (contents != NULL && contents->t == O_DICT && contents->stream) {
        walk_value(&w, resolve(r, dict_get(contents, "Filter")), 0);
        walk_value(&w, resolve(r, dict_get(contents, "DecodeParms")), 0);
    }
    if (res != NULL && res->t == O_DICT) {
        for (size_t i = 0; i < res->n; ++i) {
            const char *key = res->keys[i];
            Obj *value = resolve(r, res->items[i]);
            if (strcmp(key, "Font") == 0) {
                if (value == NULL || value->t != O_DICT) {
                    continue;
                }
                for (size_t f = 0; f < value->n; ++f) {
                    Obj *entry = value->items[f];
                    if (entry != NULL && entry->t == O_REF) {
                        walk_font(s, &w, entry, img);
                    } else {
                        walk_value(&w, entry, 0);
                    }
                }
            } else if (strcmp(key, "ProcSet") == 0) {
                continue;
            } else if (value != NULL && value->t == O_DICT) {
                walk_value(&w, value, 0);
            }
        }
    }
    /* the objects copied, each in turn: what they refer to is added to the list */
    for (size_t i = 0; i < w.n; ++i) {               /* (w.n grows as the objects are read) */
        Obj *o = read_indirect_object(r, w.list[i]);
        uint32_t entry = (uint32_t)w.list[i] << 2;
        if (o != NULL && o->stream) {
            entry |= IMAGE_COPIED_STREAM;
        }
        if (w.kind[i] == WALK_FONT) {
            entry |= IMAGE_COPIED_FONT;
        }
        img->pdf_objects = xgrow(img->pdf_objects, &img->pdf_objects_cap, img->npdf_objects + 1, sizeof *img->pdf_objects, 64);
        img->pdf_objects[img->npdf_objects] = entry;
        img->npdf_objects += 1;
        if (o == NULL) {
            continue;
        }
        if (w.kind[i] == WALK_FONT && o->t == O_DICT) {
            for (size_t k = 0; k < o->n; ++k) {
                const char *key = o->keys[k];
                if (strncmp(key, "FontDescriptor", 14) == 0 || strncmp(key, "BaseFont", 8) == 0 || strncmp(key, "Encoding", 8) == 0) {
                    continue;
                }
                walk_value(&w, o->items[k], 0);
            }
            continue;
        }
        walk_value(&w, o, 0);
    }
    free(w.seen);
    free(w.list);
    free(w.kind);
}

bool pdf_import(TexState *s, const uint8_t *file, size_t n, int page, int pagebox, Image *img) {
    (void)box_of;
    Reader r;
    Queue q = {0};
    if (!reader_open(&r, file, n)) {
        snprintf(img->error, sizeof img->error, "PDF inclusion: %s", r.err);
        reader_free(&r);
        return false;
    }
    Obj *root = resolve(&r, dict_get(r.trailer, "Root"));
    Obj *pages = root ? resolve(&r, dict_get(root, "Pages")) : NULL;
    if (!pages) { snprintf(img->error, sizeof img->error, "PDF inclusion: no page tree"); reader_free(&r); return false; }
    img->pages = (int)num_of(resolve(&r, dict_get(pages, "Count")));
    long k = page;
    Obj *pg = page >= 1 ? nth_page(&r, dict_get(root, "Pages"), &k, 0) : NULL;
    if (!pg) {
        snprintf(img->error, sizeof img->error, "PDF inclusion: required page does not exist <%d>", img->pages);
        reader_free(&r);
        return false;
    }
    /* the page box as pdfTeX's PDF library gives it: the media box; the crop box (inherited, like the media box), the media box
     * when there is none; the bleed, trim and art boxes (the page's own), the crop box when there is none; each clipped to the
     * media box (a crop box drawn a little outside the media box is common in figures) */
    double media[4];
    if (!get_box(&r, pg, "MediaBox", media)) {
        snprintf(img->error, sizeof img->error, "PDF inclusion: no page box");
        reader_free(&r);
        return false;
    }
    double crop[4];
    if (!get_box(&r, pg, "CropBox", crop)) {
        memcpy(crop, media, sizeof crop);
    }
    double box[4];
    static const char *const names[] = {"CropBox", "MediaBox", "CropBox", "BleedBox", "TrimBox", "ArtBox"};
    if (pagebox == 1) {
        memcpy(box, media, sizeof box);
    } else if (pagebox == 0 || pagebox == 2) {
        memcpy(box, crop, sizeof box);
    } else if (!own_box(&r, pg, names[pagebox], box)) {
        memcpy(box, crop, sizeof box);
    }
    box[0] = fmax(box[0], media[0]);
    box[1] = fmax(box[1], media[1]);
    box[2] = fmin(box[2], media[2]);
    box[3] = fmin(box[3], media[3]);
    /* /Rotate turns the page clockwise by a multiple of 90 degrees (another value is ignored, as pdfTeX ignores it); a quarter turn
     * exchanges the width and the height of the image */
    long rotate = 0;
    Obj *rot = inherited(&r, pg, "Rotate");
    if (rot != NULL) {
        rotate = ((long)num_of(rot) % 360 + 360) % 360;
        if (rotate % 90 != 0) {
            rotate = 0;
        }
    }
    img->kind = IMG_PDF;
    /* the log names a turned page with its turn after the file name (pdfTeX's write_img) */
    if (rotate != 0) {
        snprintf(img->label, sizeof img->label, ", page is rotated %ld degrees", rotate);
    }
    /* pdfTeX keeps the size of the box as a single-precision float, and the natural size of the image is that float times
     * 65781.76 (the scaled points of a big point), rounded: a thousandth of a point and more is lost on the way, and a figure
     * 600bp wide comes out a scaled point or two off the size the double gives */
    float width_bp = (float)(box[2] - box[0]);
    float height_bp = (float)(box[3] - box[1]);
    if (rotate == 90 || rotate == 270) {
        float turned_bp = width_bp;
        width_bp = height_bp;
        height_bp = turned_bp;
    }
    img->box_w = (double)width_bp;
    img->box_h = (double)height_bp;
    img->px_w = (int)ceil(img->box_w); img->px_h = (int)ceil(img->box_h);
    /* the content: one stream is copied as it is, several are decoded and joined */
    Obj *contents = resolve(&r, dict_get(pg, "Contents"));
    StrBuf *dict = &img->dict;
    put_text(dict, "/Type /XObject\n/Subtype /Form\n/FormType 1\n/BBox [");
    for (int i = 0; i < 4; ++i) { if (i) strbuf_append(dict, ' '); num_text(dict, box[i]); }
    put_text(dict, "]");
    /* the form is drawn with the corner of its box at the origin: the matrix pdfTeX gives a rotated page (turned about the box, its
     * lower left corner kept), then a shift by the corner */
    double matrix[6] = { 1, 0, 0, 1, 0, 0 };
    switch (rotate) {
    case 90:
        matrix[0] = 0;
        matrix[1] = -1;
        matrix[2] = 1;
        matrix[3] = 0;
        matrix[4] = box[0] - box[1];
        matrix[5] = box[1] + box[2];
        break;
    case 180:
        matrix[0] = -1;
        matrix[3] = -1;
        matrix[4] = box[0] + box[2];
        matrix[5] = box[1] + box[3];
        break;
    case 270:
        matrix[0] = 0;
        matrix[1] = 1;
        matrix[2] = -1;
        matrix[3] = 0;
        matrix[4] = box[0] + box[3];
        matrix[5] = box[1] - box[0];
        break;
    case 0:
        break;
    default:
        break;      /* (not reached: rotate is a multiple of 90 below 360) */
    }
    matrix[4] -= box[0];
    matrix[5] -= box[1];
    bool identity = matrix[0] == 1 && matrix[1] == 0 && matrix[2] == 0 && matrix[3] == 1 && matrix[4] == 0 && matrix[5] == 0;
    if (!identity) {
        put_text(dict, "\n/Matrix [");
        for (int i = 0; i < 6; ++i) {
            if (i > 0) {
                strbuf_append(dict, ' ');
            }
            num_text(dict, matrix[i]);
        }
        put_text(dict, "]");
    }
    if (!contents) {
        img->data = xmalloc(1); img->len = 0; img->raw = true;
    } else if (contents->t == O_DICT && contents->stream) {
        const Obj *flt = dict_get(contents, "Filter");
        if (!flt) { img->data = xmalloc(contents->slen_raw + 1); memcpy(img->data, file + contents->soff, contents->slen_raw); img->len = contents->slen_raw; img->raw = true; }
        else {
            put_text(dict, "\n/Filter ");
            write_value(&r, dict, flt, &q, false);
            const Obj *dp = dict_get(contents, "DecodeParms");
            if (dp) { put_text(dict, "\n/DecodeParms "); write_value(&r, dict, dp, &q, false); }
            img->data = xmalloc(contents->slen_raw + 1); memcpy(img->data, file + contents->soff, contents->slen_raw); img->len = contents->slen_raw;
        }
    } else if (contents->t == O_ARR) {
        StrBuf joined = {0};
        for (size_t i = 0; i < contents->n; ++i) {
            Obj *c = resolve(&r, contents->items[i]);
            uint8_t *dec;
            size_t dl;
            if (!c || !c->stream || !stream_decode(&r, c, &dec, &dl)) {
                snprintf(img->error, sizeof img->error, "PDF inclusion: a content stream could not be decoded");
                free(joined.data); queue_free(&q); reader_free(&r);
                return false;
            }
            for (size_t j = 0; j < dl; ++j) strbuf_append(&joined, dec[j]);
            strbuf_append(&joined, '\n');
            free(dec);
        }
        img->data = joined.data ? joined.data : xmalloc(1);
        img->len = joined.length;
        img->raw = true;
    }
    /* the resources; the objects they refer to are copied after */
    Obj *res = inherited(&r, pg, "Resources");
    put_text(dict, "\n/Resources ");
    write_value(&r, dict, res ? res : obj_new(&r, O_DICT), &q, false);
    /* the page's transparency group (not inherited): the writer puts it into the form, in it or as an object of its own, as the
     * pages that show the image decide (pdfTeX's write_epdf) */
    Obj *group = resolve(&r, dict_get(pg, "Group"));
    if (group != NULL && group->t == O_DICT) {
        img->group = IMAGE_GROUP_PDF;
        write_value(&r, &img->group_text, group, &q, false);
    }
    for (size_t i = 0; i < q.n; ++i) {
        Obj *o = read_indirect_object(&r, q.orig[i]);
        StrBuf body = {0};
        size_t slen = 0;
        const uint8_t *sdata = NULL;
        if (!o) put_text(&body, "null");
        else {
            write_value(&r, &body, o, &q, o->stream);
            if (o->stream) {
                /* the stream goes with its /Length made direct; its bytes are kept apart (no marker may be looked for in them) */
                char tmp[48];
                size_t dl = body.length;
                if (dl >= 2 && body.data[dl - 1] == '>' && body.data[dl - 2] == '>') body.length -= 2;
                snprintf(tmp, sizeof tmp, "/Length %zu >>", o->slen_raw);
                put_text(&body, tmp);
                slen = o->slen_raw;
                sdata = file + o->soff;
            }
        }
        uint32_t len = (uint32_t)body.length, sl = (uint32_t)slen;
        for (int b = 0; b < 4; ++b) strbuf_append(&img->extra, (uint8_t)(len >> (8 * b)));
        for (size_t j = 0; j < body.length; ++j) strbuf_append(&img->extra, body.data[j]);
        for (int b = 0; b < 4; ++b) strbuf_append(&img->extra, (uint8_t)(sl >> (8 * b)));
        for (size_t j = 0; j < slen; ++j) strbuf_append(&img->extra, sdata[j]);
        free(body.data);
        ++img->nextra;
    }
    img->nextra = q.n;
    if (res != NULL) {
        figure_fonts(&r, res, &q, img);
    }
    if (q.n != img->nextra) {
        /* (not reached: a font's entries refer to objects its dictionary, copied above, refers to) */
        snprintf(img->error, sizeof img->error, "PDF inclusion: a font of the page refers to objects that were not copied");
        queue_free(&q);
        reader_free(&r);
        return false;
    }
    queue_free(&q);
    walk_page(s, &r, pg, contents, res, img);
    reader_free(&r);
    img->colordepth = 0;
    return true;
}
