/* OpenType and TrueType fonts through XeTeX's interface, shaped by HarfBuzz (otfont.h).
 *
 * The parts of XeTeX this follows: find_native_font, splitFontName, loadOTfont, readCommonFeatures and read_tag_with_param
 * (XeTeX_ext.c) for the specification; XeTeXFontInst (its metrics, in single precision) and ot_get_font_metrics for the font's
 * parameters; layoutChars and getGlyphPositions (XeTeXLayoutInterface.cpp) and measure_native_node for shaping. XeTeX gives HarfBuzz
 * its own font functions over FreeType, unscaled: the advances of the hmtx table in font units, which are what HarfBuzz's own
 * OpenType functions give at a scale of one unit per em unit, as here. */
#include "tex.h"
#include "font.h"
#include "otfont.h"
#include "otnames.h"
#include "teckit.h"

#include <hb.h>
#include <hb-ot.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* An entry of the shaping memo: a text and what shaping it gave. */
typedef struct {
    uint16_t *text;
    uint32_t len;
    uint64_t hash;              /* of the text: it chooses the slot, never decides */
    OtShaped shaped;
} ShapeEnt;

/* A generation of the memo: at most SHAPE_MEMO_ENTRIES entries, found through SHAPE_MEMO_SLOTS slots (open addressing, entry index
 * + 1, 0 for an empty slot). Entries are never taken out one by one: a generation is emptied whole. */
enum { SHAPE_MEMO_ENTRIES = 1024, SHAPE_MEMO_SLOTS = 2048, SHAPE_MEMO_TEXT_MAX = 64 };
typedef struct {
    ShapeEnt *items;            /* SHAPE_MEMO_ENTRIES, made on first use */
    uint32_t *slots;            /* SHAPE_MEMO_SLOTS */
    size_t count;
} ShapeGen;

struct OtFont {
    uint32_t blob;              /* the font file */
    int index;                  /* the face of a collection */
    uint32_t mapping_blob;      /* the .tec file of mapping=, or 0 */
    char *path;                 /* where the file was found (for \XeTeXtracingfonts and messages) */
    /* derived from the bytes and the specification */
    hb_blob_t *hb_blob;
    hb_face_t *face;
    hb_font_t *font;
    hb_buffer_t *buffer;
    unsigned upem;
    float point_size;           /* XeTeXFontInst::m_pointSize */
    bool cff;
    /* the options of the specification */
    hb_feature_t *features;
    unsigned nfeatures;
    hb_script_t script;
    hb_language_t language;
    float extend, slant, embolden;
    int32_t letterspace;        /* sp */
    uint32_t rgba;
    bool colored;
    Teckit *mapping;
    /* glyph boxes in points (float), worked out on first use */
    int32_t ascent, descent;    /* sp: XeTeX's height_base and depth_base (the descent positive) */
    float *bbox;                /* 4 per glyph: xMin, yMin, xMax, yMax */
    uint8_t *bbox_known;
    unsigned nglyphs;
    /* the OpenType MATH table (XeTeX's new math fonts): whether the font has one, and its constants as get_ot_math_constant gives
     * them (sp, the three percentages as they are), worked out when the size is known */
    bool has_math;
    int32_t math_constants[OTM_CONSTANT_COUNT];
    /* the shaping memo (see "the shaping memo" below): two generations, the one entries go into (memo[memo_current]) and the one
     * before it */
    ShapeGen memo[2];
    int memo_current;
};

static void shape_ot(TexState *s, OtFont *o, const uint16_t *text, size_t len, OtShaped *out);
static void shape_memo_free(OtFont *o);

/* ---- reading tables ---- */

static unsigned be16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | (unsigned)p[1];
}

static int sbe16(const uint8_t *p) {
    int v = (int)be16(p);
    if (v >= 32768) {
        v -= 65536;
    }
    return v;
}

static int32_t sbe32(const uint8_t *p) {
    uint32_t v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    return (int32_t)v;
}

/* The bytes of a table of the face (a reference the caller destroys); *length 0 when the font has none. */
static hb_blob_t *table_of(hb_face_t *face, const char *tag, const uint8_t **data, unsigned *length) {
    hb_blob_t *b = hb_face_reference_table(face, hb_tag_from_string(tag, 4));
    *data = (const uint8_t *)hb_blob_get_data(b, length);
    if (*data == NULL) {
        *length = 0;
    }
    return b;
}

static float units_to_points(const OtFont *o, float units) {
    return (units * o->point_size) / (float)o->upem;
}

/* ---- the specification ---- */

/* splitFontName: the name, the variant (after '/' or, for a file, the face index ':n' and what follows ']'), the features (after ':'). */
typedef struct {
    char *name;                 /* "[file" or "Name" */
    char *var;                  /* without its leading '/', or NULL */
    char *feat;                 /* without its leading ':', or NULL */
    int index;
} SpecParts;

static char *copy_range(const char *from, const char *to) {
    size_t n = (size_t)(to - from);
    char *out = xmalloc(n + 1);
    memcpy(out, from, n);
    out[n] = 0;
    return out;
}

static void split_spec(const char *spec, SpecParts *out) {
    const char *name = spec;
    const char *var = NULL;
    const char *feat = NULL;
    const char *end = NULL;
    int index = 0;
    if (*name == '[') {
        bool within_file_name = true;
        ++name;
        while (*name != 0) {
            if (within_file_name && *name == ']') {
                within_file_name = false;
                if (var == NULL) {
                    var = name;
                }
            } else if (*name == ':') {
                if (within_file_name && var == NULL) {
                    var = name;
                    ++name;
                    while (*name >= '0' && *name <= '9') {
                        index = index * 10 + (*name - '0');
                        ++name;
                    }
                    --name;
                } else if (!within_file_name && feat == NULL) {
                    feat = name;
                }
            }
            ++name;
        }
        end = name;
    } else {
        while (*name != 0) {
            if (*name == '/' && var == NULL && feat == NULL) {
                var = name;
            } else if (*name == ':' && feat == NULL) {
                feat = name;
            }
            ++name;
        }
        end = name;
    }
    if (feat == NULL) {
        feat = name;
    }
    if (var == NULL) {
        var = feat;
    }
    out->name = copy_range(spec, var);
    out->var = NULL;
    if (feat > var) {
        out->var = copy_range(var + 1, feat);
    }
    out->feat = NULL;
    if (end > feat) {
        out->feat = copy_range(feat + 1, end);
    }
    out->index = index;
}

static void spec_parts_free(SpecParts *p) {
    free(p->name);
    free(p->var);
    free(p->feat);
}

/* ---- messages ---- */

static void print_bytes(TexState *s, const char *from, size_t n) {
    print_text_codes(s, (const uint8_t *)from, n);
}

/* font_feature_warning */
static void feature_warning(TexState *s, const char *spec, const char *from, size_t n) {
    bool old = begin_diagnostic(s);
    print_nl(s, "Unknown feature `");
    print_bytes(s, from, n);
    print_str(s, "' in font `");
    print_bytes(s, spec, strlen(spec));
    print_str(s, "'.");
    end_diagnostic(s, false, old);
}

/* font_mapping_warning: 1 not found, 2 not usable, 0 the tracing of a mapping loaded */
static void mapping_warning(TexState *s, const char *file, const char *font, int kind) {
    bool old = begin_diagnostic(s);
    if (kind == 0) {
        print_nl(s, "Loaded mapping `");
    } else {
        print_nl(s, "Font mapping `");
    }
    print_bytes(s, file, strlen(file));
    print_str(s, "' for font `");
    print_bytes(s, font, strlen(font));
    if (kind == 1) {
        print_str(s, "' not found.");
    } else if (kind == 2) {
        print_str(s, "' not usable;");
        print_nl(s, "bad mapping file or incorrect mapping type.");
    } else {
        print_str(s, "'.");
    }
    end_diagnostic(s, false, old);
}

/* ---- finding files ---- */

static long tracing_fonts(TexState *s) {
    return (long)cell_get(s, CELL(REGION_INT, INT_XETEXTRACINGFONTS));
}

static bool has_suffix(const char *name, const char *suffix) {
    size_t n = strlen(name);
    size_t m = strlen(suffix);
    if (n < m) {
        return false;
    }
    return strcmp(name + n - m, suffix) == 0;
}

/* A file looked for as kpathsea looks for it in the working directory and one subtree of the TeX tree: the blob of its bytes, 0 when
 * there is none. *where gets the path found (malloc'd). The working directory is a tracked read (file_identity); the tree does not
 * change during a session, as for every file of it. */
static uint32_t find_file_in(TexState *s, TreeIndex **tree, const char *sub, const char *name, char **where) {
    FileIdentity id;
    file_identity(s, name, &id);
    if (id.kind == FILE_ID_DISK) {
        *where = xstrdup(name);
        return id.id;
    }
    if (id.kind == FILE_ID_VIRTUAL) {
        tex_unsupported(s, "a font file written by the document itself (%s)", name);
    }
    if (strchr(name, '/') != NULL) {
        return 0;
    }
    char *found = tree_find_in(s, tree, sub, name);
    if (found == NULL) {
        return 0;
    }
    uint8_t *data = NULL;
    size_t length = 0;
    if (!file_read_all(found, &data, &length)) {
        tex_error(s, "NuTeX could not read the font file %s", found);
        free(found);
        return 0;
    }
    manifest_note(s, found, data, length, false);           /* (a format made from a run that read it depends on it) */
    uint32_t blob = blob_intern(s, data, length);
    free(data);
    *where = found;
    return blob;
}

/* kpse_find_file of the name with the suffixes of a format: name plus each suffix first when it has none of them, then the name. */
static uint32_t find_with_suffixes(TexState *s, TreeIndex **tree, const char *sub, const char *name, const char *const *suffixes,
                                   size_t nsuffixes, char **where) {
    bool has_one = false;
    for (size_t i = 0; i < nsuffixes; ++i) {
        if (has_suffix(name, suffixes[i])) {
            has_one = true;
        }
    }
    if (!has_one) {
        for (size_t i = 0; i < nsuffixes; ++i) {
            size_t n = strlen(name) + strlen(suffixes[i]) + 1;
            char *with = xmalloc(n);
            snprintf(with, n, "%s%s", name, suffixes[i]);
            uint32_t blob = find_file_in(s, tree, sub, with, where);
            free(with);
            if (blob != 0) {
                return blob;
            }
        }
    }
    return find_file_in(s, tree, sub, name, where);
}

/* The file of "[name]": kpathsea's OpenType format, then TrueType (XeTeX's createFontFromFile). */
static uint32_t find_font_file(TexState *s, const char *name, char **where) {
    static const char *const otf[] = {".otf", ".OTF"};
    static const char *const ttf[] = {".ttf", ".ttc", ".TTF", ".TTC", ".dfont"};
    uint32_t blob = find_with_suffixes(s, &s->ot_trees[0], "fonts/opentype", name, otf, 2, where);
    if (blob != 0) {
        return blob;
    }
    return find_with_suffixes(s, &s->ot_trees[1], "fonts/truetype", name, ttf, 5, where);
}

/* load_mapping_file: the blob of name.tec (kpathsea's misc fonts format: the working directory, then fonts/misc), 0 when there is none. */
static uint32_t find_mapping_file(TexState *s, const char *file) {
    char *where = NULL;
    uint32_t blob = find_file_in(s, &s->ot_trees[2], "fonts/misc", file, &where);
    free(where);
    return blob;
}

/* ---- options ---- */

/* read_double of XeTeX_ext.c */
static double read_double(const char **p) {
    const char *cp = *p;
    bool neg = false;
    double val = 0.0;
    if (*cp == '-') {
        neg = true;
        ++cp;
    } else if (*cp == '+') {
        ++cp;
    }
    while (*cp >= '0' && *cp <= '9') {
        val = val * 10.0 + (double)(*cp - '0');
        ++cp;
    }
    if (*cp == '.') {
        double dec = 10.0;
        ++cp;
        while (*cp >= '0' && *cp <= '9') {
            val = val + (double)(*cp - '0') / dec;
            ++cp;
            dec = dec * 10.0;
        }
    }
    *p = cp;
    if (neg) {
        return -val;
    }
    return val;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

/* read_rgb_a: up to eight hex digits; six of them get an opaque alpha */
static uint32_t read_rgb_a(const char **p) {
    uint32_t rgb = 0;
    uint32_t alpha = 0;
    int i = 0;
    const char *cp = *p;
    for (i = 0; i < 6; ++i) {
        int d = hex_digit(*cp);
        if (d < 0) {
            break;
        }
        rgb = (rgb << 4) + (uint32_t)d;
        ++cp;
    }
    rgb <<= 8;
    for (i = 0; i < 2; ++i) {
        int d = hex_digit(*cp);
        if (d < 0) {
            break;
        }
        alpha = (alpha << 4) + (uint32_t)d;
        ++cp;
    }
    if (i == 0) {
        alpha = 0xFF;
    }
    rgb += alpha;
    *p = cp;
    return rgb;
}

/* strstartswith: the text after `prefix` when `s` begins with it */
static const char *starts_with(const char *s, const char *end, const char *prefix) {
    size_t n = strlen(prefix);
    if ((size_t)(end - s) < n) {
        return NULL;
    }
    if (strncmp(s, prefix, n) != 0) {
        return NULL;
    }
    return s + n;
}

/* read_tag_with_param */
static hb_tag_t read_tag_with_param(const char *cp, const char *end, int *param) {
    const char *cp2 = cp;
    while (cp2 < end && *cp2 != '=') {
        ++cp2;
    }
    hb_tag_t tag = hb_tag_from_string(cp, (int)(cp2 - cp));
    cp = cp2;
    if (cp < end && *cp == '=') {
        bool neg = false;
        ++cp;
        if (*cp == '-') {
            neg = true;
            ++cp;
        }
        while (cp < end && *cp >= '0' && *cp <= '9') {
            *param = *param * 10 + (*cp - '0');
            ++cp;
        }
        if (neg) {
            *param = -*param;
        }
    }
    return tag;
}

static void add_feature(OtFont *o, hb_tag_t tag, uint32_t value) {
    o->features = xrealloc(o->features, (o->nfeatures + 1) * sizeof *o->features);
    o->features[o->nfeatures].tag = tag;
    o->features[o->nfeatures].value = value;
    o->features[o->nfeatures].start = 0;
    o->features[o->nfeatures].end = (unsigned int)-1;
    o->nfeatures += 1;
}

/* A mapping by its blob: the converter, or NULL with a warning. */
static Teckit *mapping_from_blob(TexState *s, uint32_t blob, const char *file, const char *font, bool warn) {
    const Blob *b = blob_get(s, blob);
    char why[256];
    bool unimplemented = false;
    Teckit *t = teckit_load(b->data, b->length, why, sizeof why, &unimplemented);
    if (t == NULL) {
        if (unimplemented) {
            tex_unsupported(s, "the TECkit mapping %s (%s)", file, why);
        }
        if (warn) {
            mapping_warning(s, file, font, 2);
        }
        return NULL;
    }
    if (warn && tracing_fonts(s) > 1) {
        mapping_warning(s, file, font, 0);
    }
    return t;
}

/* The options loadOTfont and readCommonFeatures know, in the order they test for them. */
typedef enum {
    OPT_SCRIPT, OPT_LANGUAGE, OPT_SHAPER, OPT_MAPPING, OPT_EXTEND, OPT_SLANT, OPT_EMBOLDEN, OPT_LETTERSPACE, OPT_COLOR, OPT_OTHER
} OptionKind;

/* Which option the text from `from` to `end` is: the kind, and the text after its name. */
static const char *option_kind(const char *from, const char *end, OptionKind *kind) {
    static const struct {
        const char *name;
        OptionKind kind;
    } table[] = {
        {"script", OPT_SCRIPT}, {"language", OPT_LANGUAGE}, {"shaper", OPT_SHAPER}, {"mapping", OPT_MAPPING},
        {"extend", OPT_EXTEND}, {"slant", OPT_SLANT}, {"embolden", OPT_EMBOLDEN}, {"letterspace", OPT_LETTERSPACE},
        {"color", OPT_COLOR},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; ++i) {
        const char *after = starts_with(from, end, table[i].name);
        if (after != NULL) {
            *kind = table[i].kind;
            return after;
        }
    }
    *kind = OPT_OTHER;
    return from;
}

/* loadOTfont's reading of the features. `spec` is the whole specification (for the warnings); `load` false when a session makes the
 * font again: no warnings, no lookups (the mapping's blob is known). */
static void read_options(TexState *s, OtFont *o, const char *spec, const char *feat, int32_t scaled_size, bool load) {
    double letterspace = 0.0;
    double embolden = 0.0;
    o->extend = 1.0f;
    o->slant = 0.0f;
    o->rgba = 0x000000FF;
    o->colored = false;
    o->script = HB_SCRIPT_INVALID;
    o->language = HB_LANGUAGE_INVALID;
    if (feat == NULL) {
        return;
    }
    const char *cp1 = feat;
    while (*cp1 != 0) {
        if (*cp1 == ':' || *cp1 == ';' || *cp1 == ',') {
            ++cp1;
        }
        while (*cp1 == ' ' || *cp1 == '\t') {
            ++cp1;
        }
        if (*cp1 == 0) {
            break;
        }
        const char *cp2 = cp1;
        while (*cp2 != 0 && *cp2 != ':' && *cp2 != ';' && *cp2 != ',') {
            ++cp2;
        }
        OptionKind kind = OPT_OTHER;
        const char *sep = option_kind(cp1, cp2, &kind);
        bool bad = false;
        switch (kind) {
        case OPT_SCRIPT:
            if (*sep != '=') {
                bad = true;
                break;
            }
            o->script = hb_ot_tag_to_script(hb_tag_from_string(sep + 1, (int)(cp2 - sep - 1)));
            break;
        case OPT_LANGUAGE:
            if (*sep != '=') {
                bad = true;
                break;
            }
            o->language = hb_language_from_string(sep + 1, (int)(cp2 - sep - 1));
            break;
        case OPT_SHAPER:
            if (*sep != '=') {
                bad = true;
                break;
            }
            if (load) {
                tex_unsupported(s, "the shaper= option of the font \"%s\"", spec);
            }
            break;
        case OPT_MAPPING: {
            if (*sep != '=') {
                bad = true;
                break;
            }
            char *file = xmalloc((size_t)(cp2 - sep) + 5);
            memcpy(file, sep + 1, (size_t)(cp2 - sep - 1));
            file[cp2 - sep - 1] = 0;
            strcat(file, ".tec");
            if (load) {
                uint32_t blob = find_mapping_file(s, file);
                if (blob == 0) {
                    mapping_warning(s, file, spec, 1);
                } else {
                    Teckit *t = mapping_from_blob(s, blob, file, spec, true);
                    if (t != NULL) {
                        teckit_free(o->mapping);
                        o->mapping = t;
                        o->mapping_blob = blob;
                    }
                }
            } else if (o->mapping_blob != 0 && o->mapping == NULL) {
                o->mapping = mapping_from_blob(s, o->mapping_blob, file, spec, false);
            }
            free(file);
            break;
        }
        case OPT_EXTEND:
        case OPT_SLANT:
        case OPT_EMBOLDEN:
        case OPT_LETTERSPACE: {
            if (*sep != '=') {
                bad = true;
                break;
            }
            const char *p = sep + 1;
            float value = (float)read_double(&p);
            if (kind == OPT_EXTEND) {
                o->extend = value;
            } else if (kind == OPT_SLANT) {
                o->slant = value;
            } else if (kind == OPT_EMBOLDEN) {
                embolden = value;
            } else {
                letterspace = value;
            }
            break;
        }
        case OPT_COLOR: {
            if (*sep != '=') {
                bad = true;
                break;
            }
            const char *p = sep + 1;
            const char *from = p;
            uint32_t rgba = read_rgb_a(&p);
            if (p == from + 6 || p == from + 8) {
                o->rgba = rgba;
                o->colored = true;
            } else {
                bad = true;
            }
            break;
        }
        case OPT_OTHER:
            if (*cp1 == '+') {
                int param = 0;
                hb_tag_t tag = read_tag_with_param(cp1 + 1, cp2, &param);
                if (param >= 0) {
                    param += 1;
                }
                add_feature(o, tag, (uint32_t)param);
                break;
            }
            if (*cp1 == '-') {
                hb_tag_t tag = hb_tag_from_string(cp1 + 1, (int)(cp2 - cp1 - 1));
                add_feature(o, tag, 0);
                break;
            }
            if (starts_with(cp1, cp2, "vertical") != NULL) {
                const char *cp3 = cp2;
                while (cp3 > cp1 && (cp3[-1] == ' ' || cp3[-1] == '\t')) {
                    --cp3;
                }
                if (cp3 == cp1 + 8) {
                    if (load) {
                        tex_unsupported(s, "vertical layout (the font \"%s\")", spec);
                    }
                    break;
                }
            }
            bad = true;
            break;
        }
        if (bad && load) {
            feature_warning(s, spec, cp1, (size_t)(cp2 - cp1));
        }
        cp1 = cp2;
    }
    if (embolden != 0.0) {
        o->embolden = (float)(embolden * ot_fix2d(scaled_size) / 100.0);
    }
    if (letterspace != 0.0) {
        o->letterspace = (int32_t)((letterspace / 100.0) * (double)scaled_size);
    }
    if (!o->colored) {
        o->rgba = 0x000000FF;
    }
}

/* ---- the face ---- */

static void ot_release(OtFont *o) {
    if (o->buffer != NULL) {
        hb_buffer_destroy(o->buffer);
        o->buffer = NULL;
    }
    if (o->font != NULL) {
        hb_font_destroy(o->font);
        o->font = NULL;
    }
    if (o->face != NULL) {
        hb_face_destroy(o->face);
        o->face = NULL;
    }
    if (o->hb_blob != NULL) {
        hb_blob_destroy(o->hb_blob);
        o->hb_blob = NULL;
    }
}

void otfont_free(OtFont *o) {
    if (o == NULL) {
        return;
    }
    ot_release(o);
    teckit_free(o->mapping);
    free(o->features);
    free(o->bbox);
    free(o->bbox_known);
    free(o->path);
    shape_memo_free(o);
    free(o);
}

/* The HarfBuzz objects of the font file's bytes; false when they are not a font HarfBuzz can read. */
static bool open_face(TexState *s, OtFont *o) {
    const Blob *b = blob_get(s, o->blob);
    o->hb_blob = hb_blob_create((const char *)b->data, (unsigned)b->length, HB_MEMORY_MODE_READONLY, NULL, NULL);
    o->face = hb_face_create(o->hb_blob, (unsigned)o->index);
    o->upem = hb_face_get_upem(o->face);
    o->nglyphs = hb_face_get_glyph_count(o->face);
    const uint8_t *data = NULL;
    unsigned length = 0;
    hb_blob_t *head = table_of(o->face, "head", &data, &length);
    bool has_head = length >= 54;
    hb_blob_destroy(head);
    if (!has_head || o->nglyphs == 0 || o->upem == 0) {
        ot_release(o);
        return false;
    }
    hb_blob_t *cff = table_of(o->face, "CFF ", &data, &length);
    o->cff = length > 0;
    hb_blob_destroy(cff);
    if (!o->cff) {
        hb_blob_t *cff2 = table_of(o->face, "CFF2", &data, &length);
        o->cff = length > 0;
        hb_blob_destroy(cff2);
    }
    o->font = hb_font_create(o->face);
    hb_ot_font_set_funcs(o->font);
    hb_font_set_scale(o->font, (int)o->upem, (int)o->upem);
    o->has_math = hb_ot_math_has_data(o->face) != 0;
    o->buffer = hb_buffer_create();
    free(o->bbox);
    free(o->bbox_known);
    o->bbox = xcalloc((size_t)o->nglyphs * 4 + 1, sizeof *o->bbox);
    o->bbox_known = xcalloc((size_t)o->nglyphs / 8 + 1, 1);
    return true;
}

/* getDesignSize: the design size of the GPOS 'size' feature in points, else 10 */
static double design_size(const OtFont *o) {
    unsigned design = 0;
    unsigned subfamily = 0;
    hb_ot_name_id_t name_id = HB_OT_NAME_ID_INVALID;
    unsigned low = 0;
    unsigned high = 0;
    if (hb_ot_layout_get_size_params(o->face, &design, &subfamily, &name_id, &low, &high) && design != 0) {
        /* the size feature gives PostScript points */
        return (double)design / 10.0 * 72.27 / 72.0;
    }
    return 10.0;
}

/* XeTeXFontInst's ascent and descent (FreeType's face->ascender and ->descender: hhea, else OS/2's typographic values, else its
 * Windows values), cap height, x-height and italic angle. */
typedef struct {
    float ascent, descent, cap_height, x_height, italic_angle;
} FaceMetrics;

static void face_metrics(const OtFont *o, FaceMetrics *m) {
    const uint8_t *data = NULL;
    unsigned length = 0;
    int ascender = 0;
    int descender = 0;
    hb_blob_t *hhea = table_of(o->face, "hhea", &data, &length);
    if (length >= 36) {
        ascender = sbe16(data + 4);
        descender = sbe16(data + 6);
    }
    hb_blob_destroy(hhea);
    int cap = 0;
    int xh = 0;
    hb_blob_t *os2 = table_of(o->face, "OS/2", &data, &length);
    bool has_os2 = length >= 78;
    if (has_os2) {
        unsigned version = be16(data);
        if (ascender == 0 && descender == 0) {
            int typo_ascender = sbe16(data + 68);
            int typo_descender = sbe16(data + 70);
            if (typo_ascender != 0 || typo_descender != 0) {
                ascender = typo_ascender;
                descender = typo_descender;
            } else {
                ascender = (int)be16(data + 74);
                descender = -(int)be16(data + 76);
            }
        }
        if (version >= 2 && length >= 96) {
            xh = sbe16(data + 86);
            cap = sbe16(data + 88);
        }
    }
    hb_blob_destroy(os2);
    m->ascent = units_to_points(o, (float)ascender);
    m->descent = units_to_points(o, (float)descender);
    m->cap_height = units_to_points(o, (float)cap);
    m->x_height = units_to_points(o, (float)xh);
    m->italic_angle = 0.0f;
    hb_blob_t *post = table_of(o->face, "post", &data, &length);
    if (length >= 8) {
        m->italic_angle = (float)ot_fix2d(sbe32(data + 4));
    }
    hb_blob_destroy(post);
}

/* XeTeXFontInst::getGlyphBounds, cached: the control box of the glyph's outline in points */
static const float *glyph_box(OtFont *o, uint32_t gid) {
    static const float none[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (gid >= o->nglyphs) {
        return none;
    }
    float *box = &o->bbox[4 * (size_t)gid];
    if ((o->bbox_known[gid / 8] & (1u << (gid % 8))) == 0) {
        hb_glyph_extents_t e;
        memset(&e, 0, sizeof e);
        if (!hb_font_get_glyph_extents(o->font, gid, &e)) {
            memset(&e, 0, sizeof e);
        }
        box[0] = units_to_points(o, (float)e.x_bearing);
        box[1] = units_to_points(o, (float)(e.y_bearing + e.height));
        box[2] = units_to_points(o, (float)(e.x_bearing + e.width));
        box[3] = units_to_points(o, (float)e.y_bearing);
        o->bbox_known[gid / 8] |= (uint8_t)(1u << (gid % 8));
    }
    return box;
}

static uint32_t char_glyph(const OtFont *o, uint32_t c) {
    hb_codepoint_t g = 0;
    if (!hb_font_get_nominal_glyph(o->font, c, &g)) {
        return 0;
    }
    return g;
}

/* ---- loading ---- */

/* The size a request asks for, the design size given (XeTeX's handling of `scaled` for a native font). */
static int32_t actual_size(TexState *s, long request, int32_t dsize) {
    if (request >= 0) {
        return (int32_t)request;
    }
    if (request == -1000) {
        return dsize;
    }
    return (int32_t)xn_over_d(dsize, -request, 1000, &s->remainder);
}

/* XeTeX's get_ot_math_constant for every constant of the MATH table, at the font's size: the three percentages as they are, the rest
 * in sp (D2Fix of unitsToPoints) */
static void set_math_constants(OtFont *o) {
    for (int k = 0; k < OTM_CONSTANT_COUNT; ++k) {
        o->math_constants[k] = 0;
    }
    if (!o->has_math) {
        return;
    }
    for (int k = 0; k < OTM_CONSTANT_COUNT; ++k) {
        hb_position_t v = hb_ot_math_get_constant(o->font, (hb_ot_math_constant_t)k);
        bool percentage = k == OTM_SCRIPT_PERCENT_SCALE_DOWN || k == OTM_SCRIPT_SCRIPT_PERCENT_SCALE_DOWN
                          || k == OTM_RADICAL_DEGREE_BOTTOM_RAISE_PERCENT;
        if (percentage) {
            o->math_constants[k] = (int32_t)v;
        } else {
            o->math_constants[k] = ot_d2fix(units_to_points(o, (float)v));
        }
    }
}

/* The parameters of the font (load_native_font): slant, space, its stretch and shrink, x-height, quad, extra space, cap height. */
static void set_heights(OtFont *o) {
    FaceMetrics m;
    face_metrics(o, &m);
    o->ascent = ot_d2fix(m.ascent);
    o->descent = -ot_d2fix(m.descent);
}

static void set_parameters(Font *f) {
    OtFont *o = f->ot;
    FaceMetrics m;
    face_metrics(o, &m);
    int32_t ascent = ot_d2fix(m.ascent);
    int32_t descent = ot_d2fix(m.descent);
    double slant = ot_fix2d(ot_d2fix(tan(-m.italic_angle * OT_PI / 180.0)));
    int32_t font_slant = ot_d2fix(slant * o->extend + o->slant);
    int32_t cap = ot_d2fix(m.cap_height);
    int32_t xh = ot_d2fix(m.x_height);
    if (xh == 0) {
        uint32_t g = char_glyph(o, 'x');
        if (g != 0) {
            xh = ot_d2fix(glyph_box(o, g)[3]);
        } else {
            xh = ascent / 2;
        }
    }
    if (cap == 0) {
        uint32_t g = char_glyph(o, 'X');
        if (g != 0) {
            cap = ot_d2fix(glyph_box(o, g)[3]);
        } else {
            cap = ascent;
        }
    }
    /* load_native_font: 8 parameters, and for a font with a MATH table \fontdimen9 the number of parameters and from
     * \fontdimen10 on the table's constants (first_math_fontdimen + lastMathConstant of them) */
    int np = 8;
    if (o->has_math) {
        np = OTM_FIRST_FONTDIMEN + OTM_CONSTANT_COUNT - 1;
    }
    f->np = np;
    f->param = xcalloc((size_t)np + 1, sizeof *f->param);
    f->param[0] = font_slant;
    f->param[4] = xh;
    f->param[5] = f->size;
    f->param[7] = cap;
    if (o->has_math) {
        f->param[8] = np;
        for (int k = 0; k < OTM_CONSTANT_COUNT; ++k) {
            f->param[OTM_FIRST_FONTDIMEN - 1 + k] = o->math_constants[k];
        }
    }
    (void)descent;
    set_heights(o);
}

/* The width of a space (load_native_font: new_native_character(f, " ") and the font's letterspacing) */
static int32_t space_width(TexState *s, OtFont *o) {
    uint16_t space = ' ';
    uint16_t *text = &space;
    size_t len = 1;
    uint16_t *mapped = NULL;
    if (o->mapping != NULL) {
        mapped = teckit_map(o->mapping, &space, 1, &len);
        text = mapped;
    }
    OtShaped sh;
    shape_ot(s, o, text, len, &sh);
    int32_t width = sh.width;
    ot_shaped_free(&sh);
    free(mapped);
    return width + o->letterspace;
}

/* \XeTeXtracingfonts: where the font was found */
static void trace_path(TexState *s, const char *path) {
    if (tracing_fonts(s) <= 0) {
        return;
    }
    bool old = begin_diagnostic(s);
    print_nl(s, " -> ");
    print_bytes(s, path, strlen(path));
    end_diagnostic(s, false, old);
}

/* The part of a variant that findFont leaves: the names of engines (/OT, /ICU), malloc'd ("" for none). */
static char *kept_variant(const char *var) {
    if (var == NULL) {
        return xstrdup("");
    }
    char *out = xmalloc(strlen(var) + 1);
    out[0] = 0;
    const char *cp = var;
    while (*cp != 0) {
        const char *end = cp;
        while (*end != 0 && *end != '/') {
            end += 1;
        }
        bool keep = strncmp(cp, "OT", 2) == 0 || strncmp(cp, "ICU", 3) == 0;
        if (keep) {
            if (out[0] != 0) {
                strcat(out, "/");
            }
            strncat(out, cp, (size_t)(end - cp));
        }
        cp = end;
        if (*cp == '/') {
            cp += 1;
        }
    }
    return out;
}

OtLoadResult otfont_load(TexState *s, const char *spec, long size, Font **out, char **full_name) {
    *out = NULL;
    *full_name = NULL;
    SpecParts parts;
    split_spec(spec, &parts);
    char *where = NULL;
    uint32_t blob = 0;
    int index = parts.index;
    char *name = NULL;
    char *warn_name = NULL;
    bool by_name = parts.name[0] != '[';
    if (!by_name) {
        blob = find_font_file(s, parts.name + 1, &where);
        name = xstrdup(spec);
        warn_name = xstrdup(spec);
    } else {
        OtNameMatch match;
        /* (XeTeX's findNativeFont passes the size the font is loaded at, Fix2D(scaled_size): negative for a scale, which leaves the
         * design size) */
        double size_pt = -1.0;
        if (size > 0) {
            size_pt = (double)size / 65536.0;
        }
        if (otnames_find(s, parts.name, parts.var, size_pt, &match)) {
            blob = match.blob;
            where = match.path;
            index = match.index;
            /* XeTeX's name of the font: the full name of the face found, the parts of the variant that findFont leaves (the
             * names of engines), then the features as written; its warnings name the face alone */
            char *kept = kept_variant(parts.var);
            size_t n = strlen(match.full_name) + strlen(kept) + 3;
            if (parts.feat != NULL) {
                n += strlen(parts.feat);
            }
            name = xmalloc(n);
            snprintf(name, n, "%s", match.full_name);
            if (kept[0] != 0) {
                strcat(name, "/");
                strcat(name, kept);
            }
            if (parts.feat != NULL) {
                strcat(name, ":");
                strcat(name, parts.feat);
            }
            free(kept);
            warn_name = match.full_name;
        }
    }
    if (blob == 0) {
        spec_parts_free(&parts);
        free(where);
        free(name);
        free(warn_name);
        return OT_LOAD_NOT_FOUND;
    }
    OtFont *o = xcalloc(1, sizeof *o);
    o->blob = blob;
    o->index = index;
    o->path = where;
    if (!open_face(s, o)) {
        char text[512];
        snprintf(text, sizeof text, "%s", where);
        spec_parts_free(&parts);
        otfont_free(o);
        free(name);
        free(warn_name);
        tex_unsupported(s, "the font file %s (not an OpenType or TrueType font NuTeX can read)", text);
        return OT_LOAD_NOT_FOUND;
    }
    /* the size: a scale is of the design size */
    o->point_size = 10.0f;
    int32_t dsize = ot_d2fix(design_size(o));
    int32_t scaled = actual_size(s, size, dsize);
    o->point_size = (float)ot_fix2d(scaled);
    set_math_constants(o);
    /* XeTeX traces the file of an installed font before its features are read, and that of a file after */
    if (by_name) {
        trace_path(s, o->path);
    }
    read_options(s, o, warn_name, parts.feat, scaled, true);
    if (!by_name) {
        trace_path(s, o->path);
    }
    free(warn_name);
    spec_parts_free(&parts);
    Font *f = xcalloc(1, sizeof *f);
    f->ot = o;
    f->size = scaled;
    f->dsize = dsize;
    f->bc = 1;
    f->ec = 0;
    f->bchar_label = -1;
    f->bchar = NON_CHAR;
    f->false_bchar = NON_CHAR;
    f->cs = NAME_NONE;
    set_parameters(f);
    *out = f;
    *full_name = name;
    return OT_LOAD_OK;
}

void otfont_set_space(TexState *s, Font *f) {
    int32_t space = space_width(s, f->ot);
    long scratch = 0;
    f->param[1] = space;
    f->param[2] = (int32_t)xn_over_d(space, 1, 2, &scratch);
    f->param[3] = (int32_t)xn_over_d(space, 1, 3, &scratch);
    f->param[6] = (int32_t)xn_over_d(space, 1, 3, &scratch);
}

bool otfont_reopen(TexState *s, Font *f) {
    OtFont *o = f->ot;
    if (o->blob == 0 || o->blob >= s->blobs.count) {
        return false;
    }
    if (o->mapping_blob != 0 && o->mapping_blob >= s->blobs.count) {
        return false;
    }
    if (!open_face(s, o)) {
        return false;
    }
    o->point_size = (float)ot_fix2d(f->size);
    set_math_constants(o);
    set_heights(o);
    SpecParts parts;
    split_spec(f->name, &parts);
    read_options(s, o, f->name, parts.feat, f->size, false);
    spec_parts_free(&parts);
    return true;
}

OtFont *otfont_saved(uint32_t blob, int index, uint32_t mapping_blob, const char *path) {
    OtFont *o = xcalloc(1, sizeof *o);
    o->blob = blob;
    o->index = index;
    o->mapping_blob = mapping_blob;
    o->path = xstrdup(path);
    return o;
}

uint32_t otfont_blob(const OtFont *o) {
    return o->blob;
}

int otfont_index(const OtFont *o) {
    return o->index;
}

uint32_t otfont_mapping_blob(const OtFont *o) {
    return o->mapping_blob;
}

const char *otfont_path(const OtFont *o) {
    return o->path;
}

bool otfont_is_cff(const OtFont *o) {
    return o->cff;
}

Teckit *otfont_mapping(const OtFont *o) {
    return o->mapping;
}

int32_t otfont_letterspace(const OtFont *o) {
    return o->letterspace;
}

bool otfont_colored(const OtFont *o, uint32_t *rgba) {
    *rgba = o->rgba;
    return o->colored;
}

void otfont_effects(const OtFont *o, double *extend, double *slant, double *embolden) {
    *extend = o->extend;
    *slant = o->slant;
    *embolden = o->embolden;
}

static OtFont *ot_of(TexState *s, long f) {
    OtFont *o = s->fonts[f]->ot;
    if (o == NULL || o->font == NULL) {
        tex_fatal(s, "This can't happen (not a native font)");
    }
    return o;
}

unsigned otfont_upem(TexState *s, long f) {
    return ot_of(s, f)->upem;
}

const uint8_t *otfont_file(TexState *s, long f, size_t *length) {
    const Blob *b = blob_get(s, ot_of(s, f)->blob);
    *length = b->length;
    return b->data;
}

hb_face_t *otfont_face(TexState *s, long f) {
    return ot_of(s, f)->face;
}

hb_font_t *otfont_hb_font(const OtFont *o) {
    return o->font;
}

unsigned otfont_units(const OtFont *o) {
    return o->upem;
}

/* ---- shaping ---- */

/* Whether a text needs the bidirectional algorithm: a character of a right-to-left script or a directional control. */
static bool needs_bidi(const uint16_t *text, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint32_t c = text[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len) {
            c = 0x10000 + ((c - 0xD800) << 10) + ((uint32_t)text[i + 1] - 0xDC00);
            i += 1;
        }
        if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF)) {
            return true;
        }
        if ((c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF)) {
            return true;
        }
        if (c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069)) {
            return true;
        }
    }
    return false;
}

void otfont_shape(TexState *s, long f, const uint16_t *text, size_t len, OtShaped *out) {
    shape_ot(s, ot_of(s, f), text, len, out);
}

/* ---- the shaping memo ----
 * Shaping is a function of the OtFont (its bytes and specification, fixed once it is made) and the text, and the same words are
 * shaped again and again: when they are measured, when the line breaker asks for the glyph at an end of a word (protrusion), when a
 * page is shipped, and in every build that runs their paragraph again. Each OtFont keeps what shaping gave for the texts of up to
 * SHAPE_MEMO_TEXT_MAX code units, found by the text compared in full (its hash only chooses the slot). It is bounded: two
 * generations of SHAPE_MEMO_ENTRIES entries; when the current one is full the one before it is emptied and becomes the current one,
 * and an entry found in the one before is copied into the current one. Nothing outside the font sees whether a text was found: what
 * is given out is a copy, the same as shaping it again. */

static uint64_t shape_text_hash(const uint16_t *text, size_t len) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; ++i) {
        h = (h ^ text[i]) * 1099511628211ull;
    }
    h ^= h >> 31;
    return h;
}

static void shaped_copy(const OtShaped *from, OtShaped *to) {
    to->count = from->count;
    to->width = from->width;
    to->glyphs = xmalloc(((size_t)from->count + 1) * sizeof *to->glyphs);
    to->xy = xmalloc(((size_t)from->count + 1) * 2 * sizeof *to->xy);
    if (from->count > 0) {
        memcpy(to->glyphs, from->glyphs, (size_t)from->count * sizeof *to->glyphs);
        memcpy(to->xy, from->xy, (size_t)from->count * 2 * sizeof *to->xy);
    }
}

static void shape_gen_empty(ShapeGen *g) {
    for (size_t i = 0; i < g->count; ++i) {
        free(g->items[i].text);
        ot_shaped_free(&g->items[i].shaped);
    }
    g->count = 0;
    if (g->slots != NULL) {
        memset(g->slots, 0, SHAPE_MEMO_SLOTS * sizeof *g->slots);
    }
}

static void shape_memo_free(OtFont *o) {
    for (int k = 0; k < 2; ++k) {
        shape_gen_empty(&o->memo[k]);
        free(o->memo[k].items);
        free(o->memo[k].slots);
        o->memo[k].items = NULL;
        o->memo[k].slots = NULL;
    }
}

/* The entry of generation g for the text, or NULL; *slot is where it is or where it would go. */
static ShapeEnt *shape_gen_find(const ShapeGen *g, const uint16_t *text, size_t len, uint64_t hash, size_t *slot) {
    *slot = (size_t)(hash & (SHAPE_MEMO_SLOTS - 1));
    if (g->slots == NULL) {
        return NULL;
    }
    while (g->slots[*slot] != 0) {
        ShapeEnt *e = &g->items[g->slots[*slot] - 1];
        if (e->hash == hash && e->len == len && memcmp(e->text, text, len * sizeof *text) == 0) {
            return e;
        }
        *slot = (*slot + 1) & (SHAPE_MEMO_SLOTS - 1);
    }
    return NULL;
}

/* Keeps a copy of the text and of `shaped` in the current generation (emptying the one before it first when it is full). */
static void shape_memo_put(OtFont *o, const uint16_t *text, size_t len, uint64_t hash, const OtShaped *shaped) {
    ShapeGen *g = &o->memo[o->memo_current];
    if (g->count >= SHAPE_MEMO_ENTRIES) {
        o->memo_current = 1 - o->memo_current;
        g = &o->memo[o->memo_current];
        shape_gen_empty(g);
    }
    if (g->items == NULL) {
        g->items = xcalloc(SHAPE_MEMO_ENTRIES, sizeof *g->items);
        g->slots = xcalloc(SHAPE_MEMO_SLOTS, sizeof *g->slots);
    }
    size_t slot = 0;
    if (shape_gen_find(g, text, len, hash, &slot) != NULL) {
        return;
    }
    ShapeEnt *e = &g->items[g->count];
    e->text = xmalloc((len + 1) * sizeof *e->text);
    if (len > 0) {
        memcpy(e->text, text, len * sizeof *text);
    }
    e->len = (uint32_t)len;
    e->hash = hash;
    shaped_copy(shaped, &e->shaped);
    g->count += 1;
    g->slots[slot] = (uint32_t)g->count;
}

static void shape_hb(OtFont *o, const uint16_t *text, size_t len, OtShaped *out);

static void shape_ot(TexState *s, OtFont *o, const uint16_t *text, size_t len, OtShaped *out) {
    memset(out, 0, sizeof *out);
    if (needs_bidi(text, len)) {
        tex_unsupported(s, "right-to-left text in a native font (the bidirectional algorithm of XeTeX's native words)");
    }
    if (len > SHAPE_MEMO_TEXT_MAX) {
        shape_hb(o, text, len, out);
        return;
    }
    uint64_t hash = shape_text_hash(text, len);
    size_t slot = 0;
    const ShapeEnt *found = shape_gen_find(&o->memo[o->memo_current], text, len, hash, &slot);
    if (found != NULL) {
        shaped_copy(&found->shaped, out);
        return;
    }
    found = shape_gen_find(&o->memo[1 - o->memo_current], text, len, hash, &slot);
    if (found != NULL) {
        shaped_copy(&found->shaped, out);
        shape_memo_put(o, text, len, hash, out);
        return;
    }
    shape_hb(o, text, len, out);
    shape_memo_put(o, text, len, hash, out);
}

/* Shapes the text with HarfBuzz: layoutChars and getGlyphPositions */
static void shape_hb(OtFont *o, const uint16_t *text, size_t len, OtShaped *out) {
    memset(out, 0, sizeof *out);
    hb_buffer_t *buf = o->buffer;
    hb_buffer_reset(buf);
    hb_buffer_add_utf16(buf, text, (int)len, 0, (int)len);
    hb_buffer_set_direction(buf, HB_DIRECTION_LTR);
    hb_buffer_set_script(buf, o->script);
    hb_buffer_set_language(buf, o->language);
    hb_buffer_guess_segment_properties(buf);
    static const char *const shapers[] = {"ot", NULL};
    if (!hb_shape_full(o->font, buf, o->features, o->nfeatures, shapers)) {
        hb_shape(o->font, buf, o->features, o->nfeatures);
    }
    unsigned count = hb_buffer_get_length(buf);
    hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, NULL);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(buf, NULL);
    /* getGlyphPositions: the positions in font units, then in points */
    float *px = xmalloc(((size_t)count + 1) * 2 * sizeof *px);
    float x = 0.0f;
    float y = 0.0f;
    for (unsigned i = 0; i < count; ++i) {
        px[2 * i] = x + (float)pos[i].x_offset;
        px[2 * i + 1] = y - (float)pos[i].y_offset;
        x += (float)pos[i].x_advance;
        y += (float)pos[i].y_advance;
    }
    px[2 * count] = x;
    px[2 * count + 1] = y;
    if (o->extend != 1.0f || o->slant != 0.0f) {
        for (unsigned i = 0; i <= count; ++i) {
            px[2 * i] = px[2 * i] * o->extend - px[2 * i + 1] * o->slant;
        }
    }
    for (unsigned i = 0; i <= count; ++i) {
        px[2 * i] = units_to_points(o, px[2 * i]);
        px[2 * i + 1] = units_to_points(o, px[2 * i + 1]);
    }
    uint32_t real = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (info[i].codepoint < 0xFFFE) {
            real += 1;
        }
    }
    out->glyphs = xmalloc(((size_t)real + 1) * sizeof *out->glyphs);
    out->xy = xmalloc(((size_t)real + 1) * 2 * sizeof *out->xy);
    uint32_t k = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (info[i].codepoint >= 0xFFFE) {
            continue;
        }
        out->glyphs[k] = (uint16_t)info[i].codepoint;
        out->xy[2 * k] = ot_d2fix(px[2 * i]);
        out->xy[2 * k + 1] = ot_d2fix(px[2 * i + 1]);
        k += 1;
    }
    out->count = real;
    out->width = ot_d2fix(px[2 * count]);
    if (o->letterspace != 0) {
        int32_t delta = 0;
        int32_t unit = o->letterspace;
        k = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (info[i].codepoint >= 0xFFFE) {
                continue;
            }
            int32_t advance = ot_d2fix(units_to_points(o, (float)pos[i].x_advance));
            if (advance == 0 && delta != 0) {
                delta -= unit;
            }
            out->xy[2 * k] += delta;
            delta += unit;
            k += 1;
        }
        if (delta != 0) {
            delta -= unit;
            out->width += delta;
        }
    }
    free(px);
}

void ot_shaped_free(OtShaped *sh) {
    free(sh->glyphs);
    free(sh->xy);
    memset(sh, 0, sizeof *sh);
}

void otfont_text_height_depth(TexState *s, long f, const OtShaped *sh, bool glyph_metrics, int32_t *height, int32_t *depth) {
    OtFont *o = ot_of(s, f);
    if (!glyph_metrics || sh->count == 0) {
        *height = o->ascent;
        *depth = o->descent;
        return;
    }
    float y_min = 65536.0f;
    float y_max = -65536.0f;
    for (uint32_t i = 0; i < sh->count; ++i) {
        float y = (float)ot_fix2d(-sh->xy[2 * i + 1]);
        const float *box = glyph_box(o, sh->glyphs[i]);
        if (box[1] + y < y_min) {
            y_min = box[1] + y;
        }
        if (box[3] + y > y_max) {
            y_max = box[3] + y;
        }
    }
    *height = ot_d2fix(y_max);
    *depth = -ot_d2fix(y_min);
}

void otfont_glyph_metrics(TexState *s, long f, uint32_t gid, bool glyph_metrics, int32_t *width, int32_t *height, int32_t *depth) {
    OtFont *o = ot_of(s, f);
    hb_position_t advance = hb_font_get_glyph_h_advance(o->font, gid);
    *width = ot_d2fix(units_to_points(o, (float)advance));
    if (glyph_metrics) {
        const float *box = glyph_box(o, gid);
        *height = ot_d2fix(box[3]);
        *depth = ot_d2fix(-box[1]);
        return;
    }
    *height = o->ascent;
    *depth = o->descent;
}

/* ---- queries ---- */

uint32_t otfont_char_glyph(TexState *s, long f, uint32_t c) {
    return char_glyph(ot_of(s, f), c);
}

uint32_t otfont_glyph_count(TexState *s, long f) {
    return ot_of(s, f)->nglyphs;
}

bool otfont_glyph_name(TexState *s, long f, uint32_t gid, char *out, size_t cap) {
    OtFont *o = ot_of(s, f);
    if (cap == 0) {
        return false;
    }
    out[0] = 0;
    return hb_font_get_glyph_name(o->font, gid, out, (unsigned)cap) != 0;
}

uint32_t otfont_glyph_by_name(TexState *s, long f, const char *name, size_t len) {
    OtFont *o = ot_of(s, f);
    hb_codepoint_t g = 0;
    if (!hb_font_get_glyph_from_name(o->font, name, (int)len, &g)) {
        return 0;
    }
    return g;
}

int32_t otfont_glyph_bounds(TexState *s, long f, uint32_t gid, int edge) {
    OtFont *o = ot_of(s, f);
    const float *box = glyph_box(o, gid);
    switch (edge) {
    case 1:
        return ot_d2fix(box[0]);
    case 2:
        return ot_d2fix(box[3]);
    case 3: {
        /* getglyphsidebearings: the right side bearing, the advance less the right edge */
        float width = units_to_points(o, (float)hb_font_get_glyph_h_advance(o->font, gid));
        return ot_d2fix(width - box[2]);
    }
    case 4:
        return ot_d2fix(-box[1]);
    default:
        return 0;
    }
}

/* the least and greatest character the font's cmap maps */
static void char_range(OtFont *o, uint32_t *first, uint32_t *last) {
    hb_set_t *set = hb_set_create();
    hb_face_collect_unicodes(o->face, set);
    *first = 0;
    *last = 0;
    if (!hb_set_is_empty(set)) {
        *first = hb_set_get_min(set);
        *last = hb_set_get_max(set);
    }
    hb_set_destroy(set);
}

uint32_t otfont_first_char(TexState *s, long f) {
    uint32_t first = 0;
    uint32_t last = 0;
    char_range(ot_of(s, f), &first, &last);
    return first;
}

uint32_t otfont_last_char(TexState *s, long f) {
    uint32_t first = 0;
    uint32_t last = 0;
    char_range(ot_of(s, f), &first, &last);
    return last;
}

/* XeTeX's countScripts, getIndScript, countLanguages, getIndLanguage, countFeatures and getIndFeature (XeTeXLayoutInterface.cpp),
 * quirks and all: the scripts are those of the larger of the GSUB and GPOS script lists; a script's languages are found by its
 * index in that list, in GSUB and then in GPOS under the same index, and counted in both; the features of a language are those of
 * GSUB and then GPOS, the default language standing for language 0. A list is read whole (at most OT_TAGS tags). */
enum { OT_TAGS = 1024 };

typedef struct {
    hb_tag_t tags[OT_TAGS];
    unsigned count;
} TagList;

static void larger_script_list(OtFont *o, TagList *out) {
    TagList sub;
    TagList pos;
    sub.count = OT_TAGS;
    pos.count = OT_TAGS;
    hb_ot_layout_table_get_script_tags(o->face, HB_OT_TAG_GSUB, 0, &sub.count, sub.tags);
    hb_ot_layout_table_get_script_tags(o->face, HB_OT_TAG_GPOS, 0, &pos.count, pos.tags);
    if (sub.count > pos.count) {
        *out = sub;
        return;
    }
    *out = pos;
}

uint32_t otfont_count_scripts(TexState *s, long f) {
    TagList l;
    larger_script_list(ot_of(s, f), &l);
    return l.count;
}

uint32_t otfont_script_tag(TexState *s, long f, uint32_t index) {
    TagList l;
    larger_script_list(ot_of(s, f), &l);
    if (index >= l.count) {
        return 0;
    }
    return l.tags[index];
}

/* the languages of the script at `index` of the larger list, in one table */
static unsigned language_list(OtFont *o, hb_tag_t table, unsigned index, TagList *out) {
    out->count = OT_TAGS;
    hb_ot_layout_script_get_language_tags(o->face, table, index, 0, &out->count, out->tags);
    return out->count;
}

uint32_t otfont_count_languages(TexState *s, long f, uint32_t script) {
    OtFont *o = ot_of(s, f);
    TagList scripts;
    larger_script_list(o, &scripts);
    for (unsigned i = 0; i < scripts.count; ++i) {
        if (scripts.tags[i] == script) {
            unsigned n = hb_ot_layout_script_get_language_tags(o->face, HB_OT_TAG_GSUB, i, 0, NULL, NULL);
            n += hb_ot_layout_script_get_language_tags(o->face, HB_OT_TAG_GPOS, i, 0, NULL, NULL);
            return n;
        }
    }
    return 0;
}

uint32_t otfont_language_tag(TexState *s, long f, uint32_t script, uint32_t index) {
    OtFont *o = ot_of(s, f);
    TagList scripts;
    larger_script_list(o, &scripts);
    for (unsigned i = 0; i < scripts.count; ++i) {
        if (scripts.tags[i] != script) {
            continue;
        }
        TagList langs;
        if (index < language_list(o, HB_OT_TAG_GSUB, i, &langs)) {
            return langs.tags[index];
        }
        if (index < language_list(o, HB_OT_TAG_GPOS, i, &langs)) {
            return langs.tags[index];
        }
    }
    return 0;
}

/* the features of a language of a script in one table; false when the table has not the script, or not the language (but for 0) */
static bool feature_list(OtFont *o, hb_tag_t table, hb_tag_t script, hb_tag_t language, TagList *out) {
    unsigned script_index = 0;
    if (!hb_ot_layout_table_find_script(o->face, table, script, &script_index)) {
        return false;
    }
    unsigned language_index = HB_OT_LAYOUT_DEFAULT_LANGUAGE_INDEX;
    bool found = hb_ot_layout_script_select_language(o->face, table, script_index, 1, &language, &language_index);
    if (!found && language != 0) {
        return false;
    }
    if (!found) {
        language_index = HB_OT_LAYOUT_DEFAULT_LANGUAGE_INDEX;
    }
    out->count = OT_TAGS;
    hb_ot_layout_language_get_feature_tags(o->face, table, script_index, language_index, 0, &out->count, out->tags);
    return true;
}

uint32_t otfont_count_features(TexState *s, long f, uint32_t script, uint32_t language) {
    OtFont *o = ot_of(s, f);
    static const hb_tag_t tables[2] = {HB_OT_TAG_GSUB, HB_OT_TAG_GPOS};
    uint32_t n = 0;
    for (int t = 0; t < 2; ++t) {
        TagList l;
        if (feature_list(o, tables[t], script, language, &l)) {
            n += l.count;
        }
    }
    return n;
}

uint32_t otfont_feature_tag(TexState *s, long f, uint32_t script, uint32_t language, uint32_t index) {
    OtFont *o = ot_of(s, f);
    static const hb_tag_t tables[2] = {HB_OT_TAG_GSUB, HB_OT_TAG_GPOS};
    for (int t = 0; t < 2; ++t) {
        TagList l;
        if (!feature_list(o, tables[t], script, language, &l)) {
            continue;
        }
        if (index < l.count) {
            return l.tags[index];
        }
        index -= l.count;
    }
    return 0;
}

/* getnativecharic (\fontcharic): the right side bearing as getnativecharsidebearings gives it (D2Fix of the advance less the right
 * edge of the box), negated when it is negative, else 0 */
int32_t otfont_char_italic(TexState *s, long f, uint32_t gid) {
    OtFont *o = ot_of(s, f);
    float width = units_to_points(o, (float)hb_font_get_glyph_h_advance(o->font, gid));
    const float *box = glyph_box(o, gid);
    int32_t rsb = ot_d2fix(width - box[2]);
    if (rsb < 0) {
        return -rsb;
    }
    return 0;
}

/* XeTeXFontInst::getGlyphItalCorr: how far the glyph's box reaches beyond its advance */
/* Whether the font has an OpenType MATH table (XeTeX's isOpenTypeMathFont, of is_new_mathfont) */
bool otfont_has_math(TexState *s, long f) {
    return ot_of(s, f)->has_math;
}

int32_t otfont_math_constant(TexState *s, long f, int n) {
    return ot_of(s, f)->math_constants[n];
}

/* the direction XeTeX asks HarfBuzz for: TTB for vertical variants, RTL for horizontal ones */
static hb_direction_t math_direction(bool horiz) {
    if (horiz) {
        return HB_DIRECTION_RTL;
    }
    return HB_DIRECTION_TTB;
}

static int32_t units_sp(const OtFont *o, hb_position_t v) {
    return ot_d2fix(units_to_points(o, (float)v));
}

uint32_t otfont_math_variant(TexState *s, long f, uint32_t g, unsigned n, bool horiz, int32_t *advance) {
    OtFont *o = ot_of(s, f);
    *advance = -1;
    hb_ot_math_glyph_variant_t variant[1];
    unsigned count = 1;
    hb_ot_math_get_glyph_variants(o->font, g, math_direction(horiz), n, &count, variant);
    if (count == 0) {
        return g;
    }
    *advance = units_sp(o, variant[0].advance);
    return variant[0].glyph;
}

unsigned otfont_math_assembly(TexState *s, long f, uint32_t g, bool horiz, OtMathPart **parts) {
    OtFont *o = ot_of(s, f);
    *parts = NULL;
    hb_direction_t direction = math_direction(horiz);
    unsigned count = hb_ot_math_get_glyph_assembly(o->font, g, direction, 0, NULL, NULL, NULL);
    if (count == 0) {
        return 0;
    }
    hb_ot_math_glyph_part_t *hb_parts = xcalloc(count, sizeof *hb_parts);
    unsigned got = count;
    hb_ot_math_get_glyph_assembly(o->font, g, direction, 0, &got, hb_parts, NULL);
    OtMathPart *out = xcalloc(got + 1, sizeof *out);
    for (unsigned i = 0; i < got; ++i) {
        out[i].glyph = hb_parts[i].glyph;
        out[i].extender = (hb_parts[i].flags & HB_OT_MATH_GLYPH_PART_FLAG_EXTENDER) != 0;
        out[i].start_connector = units_sp(o, hb_parts[i].start_connector_length);
        out[i].end_connector = units_sp(o, hb_parts[i].end_connector_length);
        out[i].full_advance = units_sp(o, hb_parts[i].full_advance);
    }
    free(hb_parts);
    *parts = out;
    return got;
}

int32_t otfont_min_connector_overlap(TexState *s, long f) {
    OtFont *o = ot_of(s, f);
    return units_sp(o, hb_ot_math_get_min_connector_overlap(o->font, HB_DIRECTION_RTL));
}

int32_t otfont_math_italic(TexState *s, long f, uint32_t g) {
    OtFont *o = ot_of(s, f);
    return units_sp(o, hb_ot_math_get_glyph_italics_correction(o->font, g));
}

/* getMathKernAt: the kern of glyph g at a height in font units */
static int math_kern_at(const OtFont *o, uint32_t g, int height, hb_ot_math_kern_t side) {
    return (int)hb_ot_math_get_glyph_kerning(o->font, g, side, height);
}

/* XeTeXFontInst::pointsToUnits */
static float points_to_units(const OtFont *o, float points) {
    return (points * (float)o->upem) / o->point_size;
}

/* get_ot_math_kern, in its single precision: the work is in the base glyph's units, the script's units scaled by the ratio of the
 * two sizes; each conversion to an integer truncates, as C++'s does */
int32_t otfont_math_kern(TexState *s, long f, uint32_t g, long sf, uint32_t sg, bool sub, int32_t shift_scaled) {
    if (s->fonts[f]->ot == NULL || s->fonts[sf]->ot == NULL) {
        return 0;
    }
    OtFont *font = ot_of(s, f);
    OtFont *sfont = ot_of(s, sf);
    const float *gbox = glyph_box(font, g);
    const float *sbox = glyph_box(sfont, sg);
    int g_height = (int)points_to_units(font, gbox[3]);
    int g_depth = (int)points_to_units(font, -gbox[1]);
    int sg_height = (int)points_to_units(sfont, sbox[3]);
    int sg_depth = (int)points_to_units(sfont, -sbox[1]);
    int shift = (int)points_to_units(font, (float)ot_fix2d(shift_scaled));
    float scale_factor = sfont->point_size / font->point_size;
    int rval = 0;
    if (!sub) {
        int kern = math_kern_at(font, g, (int)((float)shift - scale_factor * (float)sg_depth), HB_OT_MATH_KERN_TOP_RIGHT);
        int skern = math_kern_at(sfont, sg, -sg_depth, HB_OT_MATH_KERN_BOTTOM_LEFT);
        int top_kern = (int)((float)kern + scale_factor * (float)skern);
        kern = math_kern_at(font, g, g_height, HB_OT_MATH_KERN_TOP_RIGHT);
        skern = math_kern_at(sfont, sg, (int)((float)(g_height - shift) / scale_factor), HB_OT_MATH_KERN_BOTTOM_LEFT);
        int bot_kern = (int)((float)kern + scale_factor * (float)skern);
        rval = top_kern;
        if (bot_kern > top_kern) {
            rval = bot_kern;
        }
    } else {
        int kern = math_kern_at(font, g, (int)(scale_factor * (float)sg_height - (float)shift), HB_OT_MATH_KERN_BOTTOM_RIGHT);
        int skern = math_kern_at(sfont, sg, sg_height, HB_OT_MATH_KERN_TOP_LEFT);
        int top_kern = (int)((float)kern + scale_factor * (float)skern);
        kern = math_kern_at(font, g, -g_depth, HB_OT_MATH_KERN_BOTTOM_RIGHT);
        skern = math_kern_at(sfont, sg, (int)((float)(shift - g_depth) / scale_factor), HB_OT_MATH_KERN_TOP_LEFT);
        int bot_kern = (int)((float)kern + scale_factor * (float)skern);
        rval = top_kern;
        if (bot_kern > top_kern) {
            rval = bot_kern;
        }
    }
    return ot_d2fix(units_to_points(font, (float)rval));
}

/* XeTeX's get_ot_math_accent_pos: the glyph's top accent attachment, which HarfBuzz takes as half the glyph's advance (in whole
 * font units) when the font has no MATH table or the table does not name the glyph */
int32_t otfont_math_accent_pos(TexState *s, long f, uint32_t gid) {
    OtFont *o = ot_of(s, f);
    hb_position_t a = hb_ot_math_get_glyph_top_accent_attachment(o->font, gid);
    return ot_d2fix(units_to_points(o, (float)a));
}

int32_t otfont_italic_correction(TexState *s, long f, uint32_t gid) {
    OtFont *o = ot_of(s, f);
    float width = units_to_points(o, (float)hb_font_get_glyph_h_advance(o->font, gid));
    const float *box = glyph_box(o, gid);
    float ic = 0.0f;
    if (box[2] > width) {
        ic = box[2] - width;
    }
    return ot_d2fix(ic);
}
