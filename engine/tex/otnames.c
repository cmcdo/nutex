/* Installed fonts by name (otnames.h).
 *
 * XeTeXFontMgr keeps three maps over the fonts it has read: full names to fonts, PostScript names to fonts, and family names to
 * families, each family a map of style names (sorted, as a std::map) to fonts; the first font to claim a name keeps it. Its names come
 * from the name table (readNames): the full names (4), family names (1, replaced by the typographic family names, 16, when there are
 * any) and style names (2, replaced by 17), the Macintosh Roman names of language 0 first and the Unicode ones after in table order.
 * Here every font of the directories is read once (fonts/opentype and fonts/truetype of each NUTEX_TEXMF root, /usr/share/fonts,
 * /usr/local/share/fonts, $XDG_DATA_HOME/fonts or ~/.local/share/fonts, ~/.fonts), in the order of their paths, and findFont's
 * search and its handling of the variants /B, /I and /S= follow XeTeX's. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "otfont.h"
#include "otnames.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
    char *path;
    int index;
    char **full;                /* full names, the preferred one first */
    size_t nfull;
    char **family;
    size_t nfamily;
    char **style;
    size_t nstyle;
    char *ps;
    int weight, width, slant;
    bool is_reg, is_bold, is_italic;
    /* the optical size of the GPOS 'size' feature, in decipoints */
    unsigned design, subfamily, min_size, max_size;
    int parent;                 /* the family it was first put in, or -1 */
} Face;

typedef struct {
    const char *name;
    int face;
} NameRef;

typedef struct {
    const char *name;
    NameRef *styles;            /* sorted by name, the first font of each name */
    size_t nstyles;
    int min_weight, max_weight, min_width, max_width, min_slant, max_slant;
} Family;

typedef struct {
    bool built;
    Face *faces;
    size_t nfaces, cap;
    NameRef *full;              /* sorted, first claim kept */
    size_t nfull;
    NameRef *ps;
    size_t nps;
    Family *families;           /* sorted by name */
    size_t nfamilies;
} Index;

static Index the_index;

/* ---- reading a font file ---- */

static unsigned rd16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | (unsigned)p[1];
}

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* `length` bytes at `offset` of the file; false when the file is shorter. */
static bool read_at(FILE *f, long offset, uint8_t *out, size_t length) {
    if (fseek(f, offset, SEEK_SET) != 0) {
        return false;
    }
    return fread(out, 1, length, f) == length;
}

/* A table of the face whose directory is at `dir`: malloc'd bytes, or NULL. */
static uint8_t *read_table(FILE *f, long dir, const char *tag, uint32_t *length) {
    uint8_t head[12];
    if (!read_at(f, dir, head, 12)) {
        return NULL;
    }
    unsigned n = rd16(head + 4);
    if (n > 512) {
        return NULL;
    }
    uint8_t *records = xmalloc((size_t)n * 16 + 1);
    if (!read_at(f, dir + 12, records, (size_t)n * 16)) {
        free(records);
        return NULL;
    }
    uint8_t *table = NULL;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *r = records + 16 * (size_t)i;
        if (memcmp(r, tag, 4) != 0) {
            continue;
        }
        uint32_t offset = rd32(r + 8);
        uint32_t size = rd32(r + 12);
        if (size > 16u * 1024u * 1024u) {
            break;
        }
        table = xmalloc((size_t)size + 1);
        if (!read_at(f, (long)offset, table, size)) {
            free(table);
            table = NULL;
            break;
        }
        *length = size;
        break;
    }
    free(records);
    return table;
}

static void utf8_put(char **out, size_t *n, size_t *cap, uint32_t c) {
    uint8_t bytes[4];
    int k = utf8_encode(c, bytes);
    *out = xgrow(*out, cap, *n + (size_t)k + 1, 1, 32);
    memcpy(*out + *n, bytes, (size_t)k);
    *n += (size_t)k;
    (*out)[*n] = 0;
}

/* Mac OS Roman, 128..255 */
static const uint16_t mac_roman[128] = {
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
    0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
    0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
    0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
    0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
    0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
    0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

static char *decode_mac(const uint8_t *p, size_t n) {
    char *out = NULL;
    size_t length = 0;
    size_t cap = 0;
    utf8_put(&out, &length, &cap, 0);
    length = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = p[i];
        if (c >= 128) {
            c = mac_roman[c - 128];
        }
        utf8_put(&out, &length, &cap, c);
    }
    return out;
}

static char *decode_utf16(const uint8_t *p, size_t n) {
    char *out = NULL;
    size_t length = 0;
    size_t cap = 0;
    utf8_put(&out, &length, &cap, 0);
    length = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t c = rd16(p + i);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
            uint32_t low = rd16(p + i + 2);
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        utf8_put(&out, &length, &cap, c);
    }
    return out;
}

/* appendToList and prependToList: a name not in the list yet */
static void list_add(char ***list, size_t *n, char *name, bool first) {
    for (size_t i = 0; i < *n; ++i) {
        if (strcmp((*list)[i], name) == 0) {
            free(name);
            return;
        }
    }
    *list = xrealloc(*list, (*n + 1) * sizeof **list);
    if (first) {
        memmove(*list + 1, *list, *n * sizeof **list);
        (*list)[0] = name;
    } else {
        (*list)[*n] = name;
    }
    *n += 1;
}

static void list_free(char **list, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        free(list[i]);
    }
    free(list);
}

/* The 'size' feature of GPOS: design size, subfamily and range (decipoints); false when there is none. */
static bool read_size_feature(const uint8_t *gpos, uint32_t length, Face *face) {
    if (length < 10) {
        return false;
    }
    uint32_t list = rd16(gpos + 6);
    if (list == 0 || list + 2 > length) {
        return false;
    }
    unsigned count = rd16(gpos + list);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t rec = list + 2 + 6 * i;
        if (rec + 6 > length) {
            return false;
        }
        if (memcmp(gpos + rec, "size", 4) != 0) {
            continue;
        }
        uint32_t feature = list + rd16(gpos + rec + 4);
        if (feature + 2 > length) {
            return false;
        }
        uint32_t params = rd16(gpos + feature);
        if (params == 0) {
            return false;
        }
        uint32_t at = feature + params;
        if (at + 10 > length) {
            return false;
        }
        face->design = rd16(gpos + at);
        face->subfamily = rd16(gpos + at + 2);
        face->min_size = rd16(gpos + at + 6);
        face->max_size = rd16(gpos + at + 8);
        return true;
    }
    return false;
}

/* Reads the names and style of the face whose table directory is at `dir`; false when it has no usable name table or PostScript
 * name. */
static bool read_face(FILE *f, long dir, Face *face) {
    uint32_t length = 0;
    uint8_t *name = read_table(f, dir, "name", &length);
    if (name == NULL || length < 6) {
        free(name);
        return false;
    }
    unsigned count = rd16(name + 2);
    unsigned strings = rd16(name + 4);
    char **families16 = NULL;
    size_t nfamilies16 = 0;
    char **styles17 = NULL;
    size_t nstyles17 = 0;
    char *ps_mac = NULL;
    char *ps_unicode = NULL;
    for (unsigned i = 0; i < count; ++i) {
        size_t rec = 6 + 12 * (size_t)i;
        if (rec + 12 > length) {
            break;
        }
        unsigned platform = rd16(name + rec);
        unsigned encoding = rd16(name + rec + 2);
        unsigned language = rd16(name + rec + 4);
        unsigned id = rd16(name + rec + 6);
        unsigned n = rd16(name + rec + 8);
        unsigned offset = rd16(name + rec + 10);
        if ((size_t)strings + offset + n > length) {
            continue;
        }
        const uint8_t *text = name + strings + offset;
        char *value = NULL;
        bool preferred = false;
        if (platform == 1 && encoding == 0 && language == 0) {
            value = decode_mac(text, n);
            preferred = true;
        } else if (platform == 0 || platform == 3) {
            value = decode_utf16(text, n);
        }
        if (value == NULL) {
            continue;
        }
        switch (id) {
        case 1:
            list_add(&face->family, &face->nfamily, value, preferred);
            break;
        case 2:
            list_add(&face->style, &face->nstyle, value, preferred);
            break;
        case 4:
            list_add(&face->full, &face->nfull, value, preferred);
            break;
        case 6:
            if (preferred && ps_mac == NULL) {
                ps_mac = value;
            } else if (!preferred && ps_unicode == NULL && platform == 3) {
                ps_unicode = value;
            } else {
                free(value);
            }
            break;
        case 16:
            list_add(&families16, &nfamilies16, value, preferred);
            break;
        case 17:
            list_add(&styles17, &nstyles17, value, preferred);
            break;
        default:
            free(value);
            break;
        }
    }
    free(name);
    if (nfamilies16 > 0) {
        list_free(face->family, face->nfamily);
        face->family = families16;
        face->nfamily = nfamilies16;
    } else {
        list_free(families16, nfamilies16);
    }
    if (nstyles17 > 0) {
        list_free(face->style, face->nstyle);
        face->style = styles17;
        face->nstyle = nstyles17;
    } else {
        list_free(styles17, nstyles17);
    }
    /* FreeType's FT_Get_Postscript_Name: the Windows name first */
    if (ps_unicode != NULL) {
        face->ps = ps_unicode;
        free(ps_mac);
    } else {
        face->ps = ps_mac;
    }
    if (face->ps == NULL || face->ps[0] == 0) {
        return false;
    }
    uint8_t *os2 = read_table(f, dir, "OS/2", &length);
    if (os2 != NULL && length >= 64) {
        face->weight = (int)rd16(os2 + 4);
        face->width = (int)rd16(os2 + 6);
        unsigned sel = rd16(os2 + 62);
        face->is_reg = (sel & (1u << 6)) != 0;
        face->is_bold = (sel & (1u << 5)) != 0;
        face->is_italic = (sel & 1u) != 0;
    }
    free(os2);
    uint8_t *head = read_table(f, dir, "head", &length);
    if (head != NULL && length >= 46) {
        unsigned mac_style = rd16(head + 44);
        if ((mac_style & 1u) != 0) {
            face->is_bold = true;
        }
        if ((mac_style & 2u) != 0) {
            face->is_italic = true;
        }
    }
    free(head);
    uint8_t *post = read_table(f, dir, "post", &length);
    if (post != NULL && length >= 8) {
        int32_t angle = (int32_t)rd32(post + 4);
        face->slant = (int)(1000 * tan((double)-angle / 65536.0 * OT_PI / 180.0));
    }
    free(post);
    uint8_t *gpos = read_table(f, dir, "GPOS", &length);
    if (gpos != NULL) {
        read_size_feature(gpos, length, face);
    }
    free(gpos);
    return true;
}

static void face_free(Face *face) {
    free(face->path);
    list_free(face->full, face->nfull);
    list_free(face->family, face->nfamily);
    list_free(face->style, face->nstyle);
    free(face->ps);
}

static void add_faces_of_file(Index *x, const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    uint8_t head[12];
    if (!read_at(f, 0, head, 12)) {
        fclose(f);
        return;
    }
    long dirs[64];
    int ndirs = 0;
    if (memcmp(head, "ttcf", 4) == 0) {
        uint32_t n = rd32(head + 8);
        if (n > 64) {
            n = 64;
        }
        uint8_t offsets[256];
        if (read_at(f, 12, offsets, 4 * (size_t)n)) {
            for (uint32_t i = 0; i < n; ++i) {
                dirs[ndirs] = (long)rd32(offsets + 4 * i);
                ndirs += 1;
            }
        }
    } else {
        uint32_t tag = rd32(head);
        if (tag == 0x00010000u || memcmp(head, "OTTO", 4) == 0 || memcmp(head, "true", 4) == 0) {
            dirs[0] = 0;
            ndirs = 1;
        }
    }
    for (int i = 0; i < ndirs; ++i) {
        Face face;
        memset(&face, 0, sizeof face);
        face.parent = -1;
        if (!read_face(f, dirs[i], &face)) {
            face_free(&face);
            continue;
        }
        face.path = xstrdup(path);
        face.index = i;
        x->faces = xgrow(x->faces, &x->cap, x->nfaces + 1, sizeof *x->faces, 64);
        x->faces[x->nfaces] = face;
        x->nfaces += 1;
    }
    fclose(f);
}

static bool font_file_name(const char *name) {
    static const char *const suffixes[] = {".otf", ".OTF", ".ttf", ".TTF", ".ttc", ".TTC", ".otc", ".OTC"};
    size_t n = strlen(name);
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; ++i) {
        size_t m = strlen(suffixes[i]);
        if (n > m && strcmp(name + n - m, suffixes[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int string_compare(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* The font files under `dir`, every level, in the order of their names. */
static void collect_files(const char *dir, char ***files, size_t *n, size_t *cap, int depth) {
    if (depth > 24) {
        return;
    }
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;
    }
    char **names = NULL;
    size_t nnames = 0;
    size_t names_cap = 0;
    for (;;) {
        struct dirent *e = readdir(d);
        if (e == NULL) {
            break;
        }
        if (e->d_name[0] == '.') {
            continue;
        }
        names = xgrow(names, &names_cap, nnames + 1, sizeof *names, 32);
        names[nnames] = xstrdup(e->d_name);
        nnames += 1;
    }
    closedir(d);
    if (nnames > 1) {
        qsort(names, nnames, sizeof *names, string_compare);
    }
    for (size_t i = 0; i < nnames; ++i) {
        size_t size = strlen(dir) + strlen(names[i]) + 2;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s", dir, names[i]);
        struct stat st;
        if (stat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                collect_files(path, files, n, cap, depth + 1);
            } else if (S_ISREG(st.st_mode) && font_file_name(names[i])) {
                *files = xgrow(*files, cap, *n + 1, sizeof **files, 64);
                (*files)[*n] = path;
                *n += 1;
                path = NULL;
            }
        }
        free(path);
        free(names[i]);
    }
    free(names);
}

static int ref_compare(const void *a, const void *b) {
    const NameRef *x = a;
    const NameRef *y = b;
    int c = strcmp(x->name, y->name);
    if (c != 0) {
        return c;
    }
    if (x->face < y->face) {
        return -1;
    }
    if (x->face > y->face) {
        return 1;
    }
    return 0;
}

/* sorts the references and keeps the first claim of each name */
static size_t refs_unique(NameRef *refs, size_t n) {
    if (n == 0) {
        return 0;
    }
    qsort(refs, n, sizeof *refs, ref_compare);
    size_t kept = 1;
    for (size_t i = 1; i < n; ++i) {
        if (strcmp(refs[i].name, refs[kept - 1].name) == 0) {
            continue;
        }
        refs[kept] = refs[i];
        kept += 1;
    }
    return kept;
}

static const NameRef *refs_find(const NameRef *refs, size_t n, const char *name) {
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(refs[mid].name, name);
        if (c == 0) {
            return &refs[mid];
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static int family_compare(const void *a, const void *b) {
    const Family *x = a;
    const Family *y = b;
    return strcmp(x->name, y->name);
}

static Family *family_find(Index *x, const char *name) {
    size_t lo = 0;
    size_t hi = x->nfamilies;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(x->families[mid].name, name);
        if (c == 0) {
            return &x->families[mid];
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

/* addToMaps for every face, in order: a face whose PostScript name an earlier one has is left out. */
static void build_maps(Index *x) {
    NameRef *ps = xmalloc((x->nfaces + 1) * sizeof *ps);
    size_t nps = 0;
    bool *usable = xcalloc(x->nfaces + 1, sizeof *usable);
    {
        NameRef *all = xmalloc((x->nfaces + 1) * sizeof *all);
        for (size_t i = 0; i < x->nfaces; ++i) {
            all[i].name = x->faces[i].ps;
            all[i].face = (int)i;
        }
        nps = refs_unique(all, x->nfaces);
        for (size_t i = 0; i < nps; ++i) {
            usable[all[i].face] = true;
        }
        memcpy(ps, all, nps * sizeof *ps);
        free(all);
    }
    x->ps = ps;
    x->nps = nps;
    size_t nfull = 0;
    size_t full_cap = 0;
    NameRef *full = NULL;
    /* family names: (name, face) pairs, then a family per name with its styles */
    NameRef *fam = NULL;
    size_t nfam = 0;
    size_t fam_cap = 0;
    for (size_t i = 0; i < x->nfaces; ++i) {
        if (!usable[i]) {
            continue;
        }
        const Face *face = &x->faces[i];
        for (size_t k = 0; k < face->nfull; ++k) {
            full = xgrow(full, &full_cap, nfull + 1, sizeof *full, 256);
            full[nfull].name = face->full[k];
            full[nfull].face = (int)i;
            nfull += 1;
        }
        if (face->nfamily == 0) {
            fam = xgrow(fam, &fam_cap, nfam + 1, sizeof *fam, 256);
            fam[nfam].name = face->ps;
            fam[nfam].face = (int)i;
            nfam += 1;
        }
        for (size_t k = 0; k < face->nfamily; ++k) {
            fam = xgrow(fam, &fam_cap, nfam + 1, sizeof *fam, 256);
            fam[nfam].name = face->family[k];
            fam[nfam].face = (int)i;
            nfam += 1;
        }
    }
    x->full = full;
    x->nfull = refs_unique(full, nfull);
    if (nfam > 1) {
        qsort(fam, nfam, sizeof *fam, ref_compare);
    }
    x->families = xcalloc(nfam + 1, sizeof *x->families);
    x->nfamilies = 0;
    size_t i = 0;
    while (i < nfam) {
        size_t j = i;
        while (j < nfam && strcmp(fam[j].name, fam[i].name) == 0) {
            j += 1;
        }
        Family *family = &x->families[x->nfamilies];
        x->nfamilies += 1;
        family->name = fam[i].name;
        NameRef *styles = NULL;
        size_t nstyles = 0;
        size_t styles_cap = 0;
        for (size_t k = i; k < j; ++k) {
            Face *face = &x->faces[fam[k].face];
            if (k == i) {
                family->min_weight = face->weight;
                family->max_weight = face->weight;
                family->min_width = face->width;
                family->max_width = face->width;
                family->min_slant = face->slant;
                family->max_slant = face->slant;
            } else {
                if (face->weight < family->min_weight) {
                    family->min_weight = face->weight;
                }
                if (face->weight > family->max_weight) {
                    family->max_weight = face->weight;
                }
                if (face->width < family->min_width) {
                    family->min_width = face->width;
                }
                if (face->width > family->max_width) {
                    family->max_width = face->width;
                }
                if (face->slant < family->min_slant) {
                    family->min_slant = face->slant;
                }
                if (face->slant > family->max_slant) {
                    family->max_slant = face->slant;
                }
            }
            if (face->parent < 0) {
                face->parent = (int)(family - x->families);
            }
            for (size_t m = 0; m < face->nstyle; ++m) {
                styles = xgrow(styles, &styles_cap, nstyles + 1, sizeof *styles, 16);
                styles[nstyles].name = face->style[m];
                styles[nstyles].face = fam[k].face;
                nstyles += 1;
            }
        }
        family->styles = styles;
        family->nstyles = refs_unique(styles, nstyles);
        i = j;
    }
    /* (the families were made in name order, so the array is sorted; a face's parent is its first family in the order of the face's
     * own list, which is the order its pairs were added: the parents are set again from that) */
    for (size_t k = 0; k < x->nfaces; ++k) {
        Face *face = &x->faces[k];
        face->parent = -1;
        if (!usable[k]) {
            continue;
        }
        const char *first = face->ps;
        if (face->nfamily > 0) {
            first = face->family[0];
        }
        Family *family = family_find(x, first);
        if (family != NULL) {
            face->parent = (int)(family - x->families);
        }
    }
    (void)family_compare;
    free(fam);
    free(usable);
}

/* The directories fontconfig searches for XeTeX: the TeX tree's fonts (the roots of NUTEX_TEXMF), then the system's. */
static void build_index(Index *x) {
    char **files = NULL;
    size_t n = 0;
    size_t cap = 0;
    const char *roots = getenv("NUTEX_TEXMF");
    if (roots != NULL && roots[0] != 0) {
        char *copy = xstrdup(roots);
        char *saved = NULL;
        for (char *root = strtok_r(copy, ":", &saved); root != NULL; root = strtok_r(NULL, ":", &saved)) {
            static const char *const subs[] = {"fonts/opentype", "fonts/truetype"};
            for (size_t k = 0; k < 2; ++k) {
                size_t size = strlen(root) + strlen(subs[k]) + 2;
                char *dir = xmalloc(size);
                snprintf(dir, size, "%s/%s", root, subs[k]);
                collect_files(dir, &files, &n, &cap, 0);
                free(dir);
            }
        }
        free(copy);
    }
    collect_files("/usr/share/fonts", &files, &n, &cap, 0);
    collect_files("/usr/local/share/fonts", &files, &n, &cap, 0);
    /* the user's fonts, in the order fontconfig's fonts.conf gives them: the XDG data directory's fonts ($XDG_DATA_HOME/fonts, else
     * ~/.local/share/fonts), then ~/.fonts */
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg != NULL && xdg[0] == '/') {
        size_t size = strlen(xdg) + strlen("/fonts") + 1;
        char *dir = xmalloc(size);
        snprintf(dir, size, "%s/fonts", xdg);
        collect_files(dir, &files, &n, &cap, 0);
        free(dir);
    } else if (home != NULL && home[0] == '/') {
        size_t size = strlen(home) + strlen("/.local/share/fonts") + 1;
        char *dir = xmalloc(size);
        snprintf(dir, size, "%s/.local/share/fonts", home);
        collect_files(dir, &files, &n, &cap, 0);
        free(dir);
    }
    if (home != NULL && home[0] == '/') {
        size_t size = strlen(home) + strlen("/.fonts") + 1;
        char *dir = xmalloc(size);
        snprintf(dir, size, "%s/.fonts", home);
        collect_files(dir, &files, &n, &cap, 0);
        free(dir);
    }
    for (size_t i = 0; i < n; ++i) {
        add_faces_of_file(x, files[i]);
        free(files[i]);
    }
    free(files);
    build_maps(x);
    x->built = true;
}

/* ---- findFont ---- */

static int style_diff(const Face *f, int wt, int wd, int slant) {
    int wid_diff = abs(f->width - wd);
    if (wid_diff < 10) {
        wid_diff *= 50;
    }
    return abs(abs(f->slant) - abs(slant)) * 2 + abs(f->weight - wt) + wid_diff;
}

static int weight_width_diff(const Face *a, const Face *b) {
    if (a->weight == 0 && a->width == 0) {
        if (a->is_bold == b->is_bold) {
            return 0;
        }
        return 10000;
    }
    int wid_diff = abs(a->width - b->width);
    if (wid_diff < 10) {
        wid_diff *= 50;
    }
    return abs(a->weight - b->weight) + wid_diff;
}

static int best_from_family(const Index *x, const Family *fam, int wt, int wd, int slant) {
    int best = -1;
    for (size_t i = 0; i < fam->nstyles; ++i) {
        const Face *f = &x->faces[fam->styles[i].face];
        if (best < 0 || style_diff(f, wt, wd, slant) < style_diff(&x->faces[best], wt, wd, slant)) {
            best = fam->styles[i].face;
        }
    }
    return best;
}

static int style_of(const Family *fam, const char *style) {
    const NameRef *r = refs_find(fam->styles, fam->nstyles, style);
    if (r == NULL) {
        return -1;
    }
    return r->face;
}

/* the member of a family XeTeX takes for the family's name: one with the regular bit, else a style of a known name, else the lightest
 * and most upright */
static int family_regular(const Index *x, const Family *fam) {
    int font = -1;
    int regular = 0;
    for (size_t i = 0; i < fam->nstyles; ++i) {
        if (x->faces[fam->styles[i].face].is_reg) {
            if (regular == 0) {
                font = fam->styles[i].face;
            }
            regular += 1;
        }
    }
    if (font < 0 || regular > 1) {
        static const char *const known[] = {"Regular", "Plain", "Normal", "Roman"};
        for (size_t k = 0; k < 4; ++k) {
            int found = style_of(fam, known[k]);
            if (found >= 0) {
                font = found;
                break;
            }
        }
    }
    if (font < 0) {
        for (size_t i = 0; i < fam->nstyles; ++i) {
            const Face *f = &x->faces[fam->styles[i].face];
            if (font < 0) {
                font = fam->styles[i].face;
                continue;
            }
            const Face *b = &x->faces[font];
            int dw = abs(f->weight - 400) - abs(b->weight - 400);
            if (dw < 0 || (dw == 0 && abs(f->slant) < abs(b->slant))) {
                font = fam->styles[i].face;
            }
        }
    }
    return font;
}

static int find_face(Index *x, const char *name) {
    const NameRef *r = refs_find(x->full, x->nfull, name);
    if (r != NULL) {
        return r->face;
    }
    const char *hyphen = strchr(name, '-');
    if (hyphen != NULL && hyphen > name && hyphen[1] != 0) {
        char *family_name = xmalloc((size_t)(hyphen - name) + 1);
        memcpy(family_name, name, (size_t)(hyphen - name));
        family_name[hyphen - name] = 0;
        Family *fam = family_find(x, family_name);
        free(family_name);
        if (fam != NULL) {
            int found = style_of(fam, hyphen + 1);
            if (found >= 0) {
                return found;
            }
        }
    }
    r = refs_find(x->ps, x->nps, name);
    if (r != NULL) {
        return r->face;
    }
    Family *fam = family_find(x, name);
    if (fam != NULL) {
        return family_regular(x, fam);
    }
    return -1;
}

/* the /I request */
static int apply_italic(const Index *x, const Family *parent, int font) {
    const Face *f = &x->faces[font];
    int best = font;
    if (f->slant < parent->max_slant) {
        best = best_from_family(x, parent, f->weight, f->width, parent->max_slant);
    }
    if (best == font && f->slant > parent->min_slant) {
        best = best_from_family(x, parent, f->weight, f->width, parent->min_slant);
    }
    if (parent->min_weight == parent->max_weight && x->faces[best].is_bold != f->is_bold) {
        for (size_t i = 0; i < parent->nstyles; ++i) {
            const Face *g = &x->faces[parent->styles[i].face];
            if (g->is_bold == f->is_bold && g->is_italic != f->is_italic) {
                best = parent->styles[i].face;
                break;
            }
        }
    }
    if (best == font) {
        best = -1;
        for (size_t i = 0; i < parent->nstyles; ++i) {
            const Face *g = &x->faces[parent->styles[i].face];
            if (g->is_italic != !f->is_italic) {
                continue;
            }
            if (parent->min_weight != parent->max_weight) {
                if (best < 0 || weight_width_diff(g, f) < weight_width_diff(&x->faces[best], f)) {
                    best = parent->styles[i].face;
                }
            } else if (best < 0 && g->is_bold == f->is_bold) {
                best = parent->styles[i].face;
                break;
            }
        }
    }
    if (best >= 0) {
        return best;
    }
    return font;
}

/* the /B request */
static int apply_bold(const Index *x, const Family *parent, int font) {
    const Face *f = &x->faces[font];
    int best = font;
    if (f->weight < parent->max_weight) {
        best = best_from_family(x, parent, f->weight + (parent->max_weight - parent->min_weight) / 2 + 1, f->width, f->slant);
        if (parent->min_slant == parent->max_slant) {
            int newest = -1;
            for (size_t i = 0; i < parent->nstyles; ++i) {
                const Face *g = &x->faces[parent->styles[i].face];
                if (g->is_italic != f->is_italic) {
                    continue;
                }
                if (newest < 0 || weight_width_diff(g, &x->faces[best]) < weight_width_diff(&x->faces[newest], &x->faces[best])) {
                    newest = parent->styles[i].face;
                }
            }
            if (newest >= 0) {
                best = newest;
            }
        }
    }
    if (best == font && !f->is_bold) {
        for (size_t i = 0; i < parent->nstyles; ++i) {
            const Face *g = &x->faces[parent->styles[i].face];
            if (g->is_italic == f->is_italic && g->is_bold) {
                best = parent->styles[i].face;
                break;
            }
        }
    }
    return best;
}

bool otnames_find(TexState *s, const char *name, const char *var, double size_pt, OtNameMatch *out) {
    memset(out, 0, sizeof *out);
    Index *x = &the_index;
    if (!x->built) {
        build_index(x);
    }
    int font = find_face(x, name);
    if (font < 0) {
        return false;
    }
    bool bold = false;
    bool italic = false;
    double pt_size = size_pt;
    if (var != NULL) {
        const char *cp = var;
        while (*cp != 0) {
            if (strncmp(cp, "AAT", 3) == 0 || strncmp(cp, "ICU", 3) == 0 || strncmp(cp, "OT", 2) == 0 || strncmp(cp, "GR", 2) == 0) {
                if (strncmp(cp, "AAT", 3) == 0 || strncmp(cp, "GR", 2) == 0) {
                    tex_unsupported(s, "the /%c%c variant of the font \"%s\" (an AAT or Graphite engine)", cp[0], cp[1], name);
                }
            } else if (*cp == 'S') {
                ++cp;
                if (*cp == '=') {
                    ++cp;
                }
                pt_size = 0.0;
                while (*cp >= '0' && *cp <= '9') {
                    pt_size = pt_size * 10 + (*cp - '0');
                    ++cp;
                }
                if (*cp == '.') {
                    double dec = 1.0;
                    ++cp;
                    while (*cp >= '0' && *cp <= '9') {
                        dec = dec * 10.0;
                        pt_size = pt_size + (*cp - '0') / dec;
                        ++cp;
                    }
                }
            } else {
                for (;;) {
                    if (*cp == 'B') {
                        bold = true;
                        ++cp;
                        continue;
                    }
                    if (*cp == 'I') {
                        italic = true;
                        ++cp;
                        continue;
                    }
                    break;
                }
            }
            while (*cp != 0 && *cp != '/') {
                ++cp;
            }
            if (*cp == '/') {
                ++cp;
            }
        }
    }
    const Face *chosen = &x->faces[font];
    if (chosen->parent >= 0) {
        const Family *parent = &x->families[chosen->parent];
        if (italic) {
            font = apply_italic(x, parent, font);
        }
        if (bold) {
            font = apply_bold(x, parent, font);
        }
        /* the optical size */
        chosen = &x->faces[font];
        int dsize = 100;
        if (chosen->design != 0) {
            dsize = (int)chosen->design;
        }
        if (pt_size < 0.0) {
            pt_size = dsize / 10.0;
        }
        if (chosen->subfamily != 0 && pt_size > 0.0) {
            double decipoints = pt_size * 10.0;
            double best_mismatch = fmax((double)chosen->min_size - decipoints, decipoints - (double)chosen->max_size);
            if (best_mismatch > 0.0) {
                int best = font;
                for (size_t i = 0; i < parent->nstyles; ++i) {
                    const Face *g = &x->faces[parent->styles[i].face];
                    if (g->subfamily != chosen->subfamily) {
                        continue;
                    }
                    double mismatch = fmax((double)g->min_size - decipoints, decipoints - (double)g->max_size);
                    if (mismatch < best_mismatch) {
                        best = parent->styles[i].face;
                        best_mismatch = mismatch;
                    }
                    if (best_mismatch <= 0.0) {
                        break;
                    }
                }
                font = best;
            }
        }
    }
    const Face *face = &x->faces[font];
    /* the bytes are a tracked read (a FILE cell): an edited font file is seen by the next build, as any file read is */
    FileIdentity id;
    file_identity(s, face->path, &id);
    if (id.kind != FILE_ID_DISK) {
        tex_error(s, "NuTeX could not read the font file %s", face->path);
        return false;
    }
    out->blob = id.id;
    out->index = face->index;
    out->path = xstrdup(face->path);
    if (face->nfull > 0) {
        out->full_name = xstrdup(face->full[0]);
    } else {
        out->full_name = xstrdup(face->ps);
    }
    return true;
}
