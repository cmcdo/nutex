/* Virtual fonts (M11). A font whose TFM file has a .vf file next to it in the TeX tree is virtual: the characters of the page are
 * not drawn from the font itself but by the packet the VF file has for each of them, a short DVI program that sets characters of
 * other (real) fonts, rules, moves and pushes. pdfTeX does this when it writes a page; so does the core, when a page is shipped:
 * a character of a virtual font becomes the operations of its packet. The VF files are kept as derived data, keyed on the file
 * they were read from (vf_probe). */
#include "tex.h"
#include "font.h"

#include <string.h>

typedef struct { int32_t k; char *area, *name; int32_t scale, design; long real; int32_t real_z; } VfFontDef;     /* real: font id for the size real_z of the virtual font, -1 not loaded yet */
typedef struct { int c; size_t off, len; } VfPacket;
typedef struct Vf {
    char *name;
    VfFontDef *fonts; size_t nfonts;
    VfPacket *pk; size_t npk;
    uint8_t *data; size_t length;
    bool absent;
    FileIdentity where;             /* where the data was read: a file of the working directory or of this run, or the tree (FILE_ID_NONE) */
} Vf;

struct VfCache { Vf *v; size_t n, cap; TreeIndex *tree; };

static uint32_t be(const uint8_t *p, int n) { uint32_t v = 0; for (int i = 0; i < n; ++i) v = v * 256 + p[i]; return v; }

/* TFM's store_scaled: the fix_word with bytes a b c d times the size z */
static int32_t scaled(int a, int b, int c, int d, int32_t z) {
    int32_t alpha = 16;
    while (z >= 0x800000) { z /= 2; alpha += alpha; }
    int32_t beta = 256 / alpha;
    alpha *= z;
    int32_t sw = (((d * z) / 256 + c * z) / 256 + b * z) / beta;
    if (a == 0) return sw;
    if (a == 255) return sw - alpha;
    return 0;
}
static int32_t scaled_raw(const uint8_t *p, int32_t z) { return scaled(p[0], p[1], p[2], p[3], z); }

/* The fix_word of four bytes times the size z, as a VF packet's moves are read (page.c, for the packets of letterspaced fonts). */
int32_t vf_fix_scaled(const uint8_t bytes[4], int32_t z) {
    return scaled_raw(bytes, z);
}

static bool vf_parse(Vf *v) {
    const uint8_t *d = v->data;
    size_t n = v->length, p = 0;
    if (n < 15 || d[0] != 247 || d[1] != 202) return false;
    p = 3 + d[2] + 8;
    while (p < n) {
        int op = d[p];
        if (op >= 243 && op <= 246) {
            int w = op - 242;
            if (p + 1 + w + 14 > n) return false;
            VfFontDef f;
            memset(&f, 0, sizeof f);
            f.k = (int32_t)be(d + p + 1, w);
            size_t q = p + 1 + (size_t)w + 4;
            f.scale = (int32_t)be(d + q, 4); q += 4;
            f.design = (int32_t)be(d + q, 4); q += 4;
            size_t al = d[q], nl = d[q + 1];
            q += 2;
            if (q + al + nl > n) return false;
            f.area = xmalloc(al + 1); memcpy(f.area, d + q, al); f.area[al] = 0;
            f.name = xmalloc(nl + 1); memcpy(f.name, d + q + al, nl); f.name[nl] = 0;
            f.real = -1;
            v->fonts = xrealloc(v->fonts, (v->nfonts + 1) * sizeof *v->fonts);
            v->fonts[v->nfonts++] = f;
            p = q + al + nl;
        } else if (op <= 241) {
            if (p + 5 > n) return false;
            size_t len = op;
            VfPacket k = {d[p + 1], p + 5, len};
            if (p + 5 + len > n) return false;
            v->pk = xrealloc(v->pk, (v->npk + 1) * sizeof *v->pk);
            v->pk[v->npk++] = k;
            p += 5 + len;
        } else if (op == 242) {
            if (p + 9 > n) return false;
            size_t len = be(d + p + 1, 4);
            VfPacket k = {(int)be(d + p + 5, 4), p + 13, len};
            if (p + 13 + len > n) return false;
            v->pk = xrealloc(v->pk, (v->npk + 1) * sizeof *v->pk);
            v->pk[v->npk++] = k;
            p += 13 + len;
        } else if (op == 248) return true;
        else return false;
    }
    return false;
}

static void vf_free(Vf *v) {
    for (size_t i = 0; i < v->nfonts; ++i) { free(v->fonts[i].area); free(v->fonts[i].name); }
    free(v->fonts); free(v->pk); free(v->data); free(v->name);
}

void vf_cache_free(struct VfCache *c) {
    if (!c) return;
    for (size_t i = 0; i < c->n; ++i) vf_free(&c->v[i]);
    free(c->v);
    tree_free(c->tree);
    free(c);
}

/* The entry of the cache for the font named `name`, or NULL. */
static Vf *vf_entry(struct VfCache *c, const char *name) {
    for (size_t i = 0; i < c->n; ++i) {
        if (!strcmp(c->v[i].name, name)) {
            return &c->v[i];
        }
    }
    return NULL;
}

/* Reads and parses the .vf file of font f into `v` (named, otherwise empty), found where `where` says. A file of the TeX tree that
 * cannot be fetched leaves `v` as it found it and the reason in `fetch_why` (of VF_FETCH_WHY_MAX bytes; empty otherwise). */
enum { VF_FETCH_WHY_MAX = 1024 };
static void vf_load(TexState *s, struct VfCache *c, Vf *v, const char *file, const FileIdentity *where, char *fetch_why) {
    fetch_why[0] = 0;
    uint8_t *data = NULL;
    size_t length = 0;
    bool found = false;
    if (where->kind != FILE_ID_NONE) {
        found = read_file_any(s, file, &data, &length);
    } else {
        char *path = NULL;
        if (tree_get(&c->tree, "fonts/vf", file, &path, fetch_why, VF_FETCH_WHY_MAX) == TREE_FAILED) {
            return;
        }
        if (path) {
            found = file_read_all(path, &data, &length);
            if (found) {
                manifest_note(s, path, data, length, false);
            }
            free(path);
        }
    }
    if (!found) {
        v->absent = true;
        return;
    }
    v->data = data;
    v->length = length;
    if (!vf_parse(v)) {
        print_err(s, "pdfTeX error: virtual font ");
        print_str(s, v->name);
        print_str(s, " is bad");
        error_end(s);
        v->absent = true;
    }
}

/* Whether font f is virtual (asked once per page and font, page.c). The lookup of its .vf file is made every time, so the piece
 * that ships the page reads the same cells whatever this process cached before, and the cached data is used only when it was read
 * from the file the lookup finds now (a file of the working directory or of this run, by content; else the TeX tree, which does
 * not change during a session). The real fonts of the packets are looked up again on the first use after each probe
 * (font_load_hidden makes the reads of that lookup). The cache holds one entry per name: the data of the file last found. */
bool vf_probe(TexState *s, struct VfCache **cache, long f) {
    if (!*cache) {
        *cache = xcalloc(1, sizeof **cache);
    }
    struct VfCache *c = *cache;
    const char *name = font_of(s, f)->name;
    char file[300];
    snprintf(file, sizeof file, "%s.vf", name);
    FileIdentity where;
    file_identity(s, file, &where);
    Vf *v = vf_entry(c, name);
    char fetch_why[VF_FETCH_WHY_MAX];
    fetch_why[0] = 0;
    if (v && (v->where.kind != where.kind || v->where.id != where.id)) {
        vf_free(v);                     /* another file now: read it again in place */
        memset(v, 0, sizeof *v);
        v->name = xstrdup(name);
        v->where = where;
        vf_load(s, c, v, file, &where, fetch_why);
    } else if (!v) {
        c->v = xrealloc(c->v, (c->n + 1) * sizeof *c->v);
        v = &c->v[c->n];
        c->n += 1;
        memset(v, 0, sizeof *v);
        v->name = xstrdup(name);
        v->where = where;
        vf_load(s, c, v, file, &where, fetch_why);
    }
    if (fetch_why[0] != 0) {
        /* the entry goes (the next build looks again), and the job ends */
        vf_free(v);
        size_t at = (size_t)(v - c->v);
        c->v[at] = c->v[c->n - 1];
        c->n -= 1;
        tex_fetch_failed(s, fetch_why);
    }
    if (v->absent) {
        return false;
    }
    for (size_t i = 0; i < v->nfonts; ++i) {
        v->fonts[i].real = -1;
    }
    return true;
}

/* The operations of the packet of character code of virtual font f, drawn with the reference point at (h0, v0). The callbacks
 * put a character of a real font and a rule into the page being built. Font f was probed for this page (vf_probe). */
void vf_char(TexState *s, struct VfCache **cache, long f, int code, int32_t h0, int32_t v0, VfSink *sink) {
    if (!*cache) {
        tex_fatal(s, "internal error: a character of a virtual font before its font was probed");
    }
    Vf *v = vf_entry(*cache, font_of(s, f)->name);
    if (!v || v->absent) {
        tex_fatal(s, "internal error: a character of a virtual font before its font was probed");
    }
    const VfPacket *pk = NULL;
    for (size_t i = 0; i < v->npk; ++i) if (v->pk[i].c == code) { pk = &v->pk[i]; break; }
    if (!pk) return;
    int32_t z = font_of(s, f)->size;
    long cur_font = v->nfonts ? 0 : -1;                       /* index into v->fonts: the first one defined */
    int32_t h = 0, vv = 0, w = 0, x = 0, y = 0, zz = 0;
    struct { int32_t h, v, w, x, y, z; } stack[64];
    int sp = 0;
    /* (the sink may expand another virtual font, which can move the cache's entries: the packet is found again after each character) */
    const char *vf_name = font_of(s, f)->name;
    size_t packet_offset = pk->off;
    size_t packet_length = pk->len;
    const uint8_t *d = v->data + packet_offset, *end = d + packet_length;
    while (d < end) {
        int op = *d++;
        #define NEED(n) do { if (d + (n) > end) return; } while (0)
        if (op < 128 || (op >= 128 && op <= 131) || (op >= 133 && op <= 136)) {
            int c, put = 0;
            if (op < 128) c = op;
            else if (op <= 131) { int w4 = op - 127; NEED(w4); c = (int)be(d, w4); d += w4; }
            else { put = 1; int w4 = op - 132; NEED(w4); c = (int)be(d, w4); d += w4; }
            if (cur_font < 0) return;
            VfFontDef *fd = &v->fonts[cur_font];
            if (fd->real < 0 || fd->real_z != z) {
                int32_t size = scaled_raw((const uint8_t[]){(uint8_t)(fd->scale >> 24), (uint8_t)(fd->scale >> 16), (uint8_t)(fd->scale >> 8), (uint8_t)fd->scale}, z);
                fd->real = font_load_hidden(s, fd->area, fd->name, size);
                fd->real_z = z;
                if (fd->real < 0 || fd->real_z != z) {
                    print_err(s, "pdfTeX error: font ");
                    print_str(s, fd->name);
                    print_str(s, " of a virtual font not found");
                    error_end(s);
                    return;
                }
            }
            long rfont = fd->real;
            if (font_of(s, f)->base1 != 0 && font_of(s, f)->ratio != 0) {
                /* an expanded virtual font expands the fonts of its packets, with instances of its own (Font.vf1) */
                rfont = font_vf_expanded(s, f, cur_font, (long)v->nfonts, rfont);
            }
            const Font *rf = font_of(s, rfont);
            const CharInfo *ci = font_info_of(rf, c);
            size_t read = (size_t)(d - (v->data + packet_offset));
            sink->put_char(sink->ctx, rfont, c, h0 + h, v0 + vv);
            v = vf_entry(*cache, vf_name);
            if (v == NULL || v->absent || v->data == NULL) {
                tex_fatal(s, "internal error: a virtual font left the cache while its packet was read");
            }
            d = v->data + packet_offset + read;
            end = v->data + packet_offset + packet_length;
            if (!put) h += ci ? ci->wd : 0;
        } else if (op == 132 || op == 137) {
            NEED(8);
            int32_t a = (int32_t)be(d, 4), b = (int32_t)be(d + 4, 4);
            d += 8;
            int32_t ht = scaled_raw((const uint8_t[]){(uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a}, z);
            int32_t wd = scaled_raw((const uint8_t[]){(uint8_t)(b >> 24), (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b}, z);
            if (ht > 0 && wd > 0) sink->put_rule(sink->ctx, h0 + h, v0 + vv, wd, ht);
            if (op == 132) h += wd;
        } else if (op == 138) {
        } else if (op == 141) {
            if (sp < 64) { stack[sp].h = h; stack[sp].v = vv; stack[sp].w = w; stack[sp].x = x; stack[sp].y = y; stack[sp].z = zz; ++sp; }
        } else if (op == 142) {
            if (sp > 0) { --sp; h = stack[sp].h; vv = stack[sp].v; w = stack[sp].w; x = stack[sp].x; y = stack[sp].y; zz = stack[sp].z; }
        } else if ((op >= 143 && op <= 146) || (op >= 148 && op <= 151) || (op >= 153 && op <= 156) ||
                   (op >= 157 && op <= 160) || (op >= 162 && op <= 165) || (op >= 167 && op <= 170)) {
            int base = op <= 146 ? 143 : op <= 151 ? 148 : op <= 156 ? 153 : op <= 160 ? 157 : op <= 165 ? 162 : 167;
            int w4 = op - base + 1;
            NEED(w4);
            int32_t val = (int32_t)be(d, w4);
            if (w4 < 4 && (val & (1 << (8 * w4 - 1)))) val -= 1 << (8 * w4);      /* signed */
            d += w4;
            uint8_t raw[4];
            /* a number of w4 bytes is the low part of a fix_word of four bytes */
            uint32_t u = (uint32_t)val;
            raw[0] = (uint8_t)(u >> 24); raw[1] = (uint8_t)(u >> 16); raw[2] = (uint8_t)(u >> 8); raw[3] = (uint8_t)u;
            int32_t sv = scaled_raw(raw, z);
            if (op <= 146) h += sv;
            else if (op <= 151) { w = sv; h += w; }
            else if (op <= 156) { x = sv; h += x; }
            else if (op <= 160) vv += sv;
            else if (op <= 165) { y = sv; vv += y; }
            else { zz = sv; vv += zz; }
        } else if (op == 147) h += w;
        else if (op == 152) h += x;
        else if (op == 161) vv += y;
        else if (op == 166) vv += zz;
        else if ((op >= 171 && op <= 234) || (op >= 235 && op <= 238)) {
            long k;
            if (op <= 234) k = op - 171;
            else { int w4 = op - 234; NEED(w4); k = (long)be(d, w4); d += w4; }
            long idx = -1;
            for (size_t i = 0; i < v->nfonts; ++i) if (v->fonts[i].k == k) idx = (long)i;
            if (idx < 0) return;
            cur_font = idx;
        } else if (op >= 239 && op <= 242) {
            int w4 = op - 238;
            NEED(w4);
            uint32_t len = be(d, w4);
            d += w4;
            NEED(len);
            sink->special(sink->ctx, d, len, h0 + h, v0 + vv);
            d += len;
        } else return;
        #undef NEED
    }
}
