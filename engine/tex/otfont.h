/* OpenType and TrueType fonts of a Unicode document, loaded through XeTeX's interface (\font\x="[file]:features" and
 * \font\x="Name:features") and shaped by HarfBuzz as XeTeX shapes them (otfont.c).
 *
 * An OtFont hangs off its Font (font.h, Font.ot) and is identity data like the Font: it is made from the bytes of the font file (a
 * blob), the bytes of its TECkit mapping (a blob, or none) and the specification as written after \font, and nothing else, so that a
 * session can make it again from the same three (otfont_reopen). The HarfBuzz objects it holds are derived from the bytes.
 *
 * XeTeX does its arithmetic in single precision (XeTeXFontInst::unitsToPoints) and turns the results into scaled points with D2Fix;
 * the functions here do the same, so that widths, heights and positions are XeTeX's to the scaled point. */
#ifndef NUTEX_TEX_OTFONT_H
#define NUTEX_TEX_OTFONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "state.h"

struct Font;
struct Teckit;
typedef struct OtFont OtFont;

#define OT_PI 3.14159265358979323846

/* XeTeX's D2Fix and Fix2D (XeTeX_ext.h) */
static inline int32_t ot_d2fix(double d) {
    return (int32_t)(d * 65536.0 + 0.5);
}
static inline double ot_fix2d(int32_t f) {
    return (double)f / 65536.0;
}

/* What \font found: the native font of a specification at a size. */
typedef enum {
    OT_LOAD_OK,             /* *out is a new Font with its OtFont */
    OT_LOAD_NOT_FOUND       /* no font file or installed font of that name: the caller tries a TFM file, or reports */
} OtLoadResult;

/* Loads the native font of `spec` (the name as written after \font, quotes removed: "[file]:features" or "Name/B:features") at
 * `size` (TeX's convention: > 0 an at-size, -1000 the design size, other negatives a scale). Warnings about unknown features and
 * mappings are printed as XeTeX prints them. The Font has no name, area or blob yet (font.c interns it); *full_name is the name XeTeX
 * gives it (the specification of a file; the face's full name, variant and features of an installed font), malloc'd. */
OtLoadResult otfont_load(TexState *s, const char *spec, long size, struct Font **out, char **full_name);
/* The parameters of a new font that come from the width of its space (1, 2, 3 and 6): set once the Font from otfont_load is known
 * not to be one loaded already, as load_native_font shapes the space only for a new font. */
void otfont_set_space(TexState *s, struct Font *f);
/* Makes the derived state of a font a session loaded (the HarfBuzz objects and the mapping) from its blobs and specification;
 * false when they cannot be read (a damaged session). */
bool otfont_reopen(TexState *s, struct Font *f);
void otfont_free(OtFont *o);
/* What the session keeps of an OtFont, besides the Font's own fields: the font file's blob, the face index, the mapping's blob (0 for
 * none) and where the file was found. */
uint32_t otfont_blob(const OtFont *o);
int otfont_index(const OtFont *o);
uint32_t otfont_mapping_blob(const OtFont *o);
const char *otfont_path(const OtFont *o);
OtFont *otfont_saved(uint32_t blob, int index, uint32_t mapping_blob, const char *path);   /* (session.c) before otfont_reopen */

/* ---- shaping ---- */

/* A shaped text: glyph ids and their positions (x, and y with down positive, as XeTeX's locations) in scaled points, the advance of
 * each glyph (sp, for letterspacing) and the width of the whole. */
typedef struct {
    uint32_t count;
    uint16_t *glyphs;
    int32_t *xy;                /* 2 * count */
    int32_t width;
} OtShaped;
/* Shapes `len` UTF-16 code units of `text` in font f as XeTeX's measure_native_node does; the arrays are malloc'd (count may be 0). */
void otfont_shape(TexState *s, long f, const uint16_t *text, size_t len, OtShaped *out);
void ot_shaped_free(OtShaped *sh);
/* The height and depth of a shaped text: the font's ascent and descent, or with \XeTeXuseglyphmetrics the extent of its glyphs. */
void otfont_text_height_depth(TexState *s, long f, const OtShaped *sh, bool glyph_metrics, int32_t *height, int32_t *depth);
/* A glyph by itself (\XeTeXglyph): its advance width, height and depth. */
void otfont_glyph_metrics(TexState *s, long f, uint32_t gid, bool glyph_metrics, int32_t *width, int32_t *height, int32_t *depth);

/* ---- queries ---- */
uint32_t otfont_char_glyph(TexState *s, long f, uint32_t c);           /* the font's glyph for a character, 0 for none */
uint32_t otfont_glyph_count(TexState *s, long f);
bool otfont_glyph_name(TexState *s, long f, uint32_t gid, char *out, size_t cap);
uint32_t otfont_glyph_by_name(TexState *s, long f, const char *name, size_t len);   /* 0 for none */
int32_t otfont_glyph_bounds(TexState *s, long f, uint32_t gid, int edge);   /* \XeTeXglyphbounds: 1 left, 2 top, 3 right, 4 bottom */
uint32_t otfont_first_char(TexState *s, long f);
uint32_t otfont_last_char(TexState *s, long f);
/* OpenType layout queries (\XeTeXOTcountscripts and its kin): the tags of GSUB and GPOS together, in XeTeX's order. */
uint32_t otfont_count_scripts(TexState *s, long f);
uint32_t otfont_script_tag(TexState *s, long f, uint32_t index);
uint32_t otfont_count_languages(TexState *s, long f, uint32_t script);
uint32_t otfont_language_tag(TexState *s, long f, uint32_t script, uint32_t index);
uint32_t otfont_count_features(TexState *s, long f, uint32_t script, uint32_t language);
uint32_t otfont_feature_tag(TexState *s, long f, uint32_t script, uint32_t language, uint32_t index);
bool otfont_is_cff(const OtFont *o);
struct Teckit *otfont_mapping(const OtFont *o);
int32_t otfont_letterspace(const OtFont *o);
bool otfont_colored(const OtFont *o, uint32_t *rgba);
void otfont_effects(const OtFont *o, double *extend, double *slant, double *embolden);
unsigned otfont_upem(TexState *s, long f);
bool otfont_has_math(TexState *s, long f);                              /* an OpenType MATH table (XeTeX's new math fonts) */

/* ---- the MATH table (XeTeX's OpenType math: XeTeXOTMath.cpp) ----
 * The constants of the MATH table in its order, as xetex.web names them (and HarfBuzz numbers them). A font with a MATH table has
 * them as \fontdimen OTM_FIRST_FONTDIMEN + k (and \fontdimen9 the number of its parameters), as XeTeX's load_native_font gives. */
enum {
    OTM_SCRIPT_PERCENT_SCALE_DOWN = 0, OTM_SCRIPT_SCRIPT_PERCENT_SCALE_DOWN, OTM_DELIMITED_SUB_FORMULA_MIN_HEIGHT,
    OTM_DISPLAY_OPERATOR_MIN_HEIGHT, OTM_MATH_LEADING, OTM_AXIS_HEIGHT, OTM_ACCENT_BASE_HEIGHT, OTM_FLATTENED_ACCENT_BASE_HEIGHT,
    OTM_SUBSCRIPT_SHIFT_DOWN, OTM_SUBSCRIPT_TOP_MAX, OTM_SUBSCRIPT_BASELINE_DROP_MIN, OTM_SUPERSCRIPT_SHIFT_UP,
    OTM_SUPERSCRIPT_SHIFT_UP_CRAMPED, OTM_SUPERSCRIPT_BOTTOM_MIN, OTM_SUPERSCRIPT_BASELINE_DROP_MAX, OTM_SUB_SUPERSCRIPT_GAP_MIN,
    OTM_SUPERSCRIPT_BOTTOM_MAX_WITH_SUBSCRIPT, OTM_SPACE_AFTER_SCRIPT, OTM_UPPER_LIMIT_GAP_MIN, OTM_UPPER_LIMIT_BASELINE_RISE_MIN,
    OTM_LOWER_LIMIT_GAP_MIN, OTM_LOWER_LIMIT_BASELINE_DROP_MIN, OTM_STACK_TOP_SHIFT_UP, OTM_STACK_TOP_DISPLAY_STYLE_SHIFT_UP,
    OTM_STACK_BOTTOM_SHIFT_DOWN, OTM_STACK_BOTTOM_DISPLAY_STYLE_SHIFT_DOWN, OTM_STACK_GAP_MIN, OTM_STACK_DISPLAY_STYLE_GAP_MIN,
    OTM_STRETCH_STACK_TOP_SHIFT_UP, OTM_STRETCH_STACK_BOTTOM_SHIFT_DOWN, OTM_STRETCH_STACK_GAP_ABOVE_MIN,
    OTM_STRETCH_STACK_GAP_BELOW_MIN, OTM_FRACTION_NUMERATOR_SHIFT_UP, OTM_FRACTION_NUMERATOR_DISPLAY_STYLE_SHIFT_UP,
    OTM_FRACTION_DENOMINATOR_SHIFT_DOWN, OTM_FRACTION_DENOMINATOR_DISPLAY_STYLE_SHIFT_DOWN, OTM_FRACTION_NUMERATOR_GAP_MIN,
    OTM_FRACTION_NUM_DISPLAY_STYLE_GAP_MIN, OTM_FRACTION_RULE_THICKNESS, OTM_FRACTION_DENOMINATOR_GAP_MIN,
    OTM_FRACTION_DENOM_DISPLAY_STYLE_GAP_MIN, OTM_SKEWED_FRACTION_HORIZONTAL_GAP, OTM_SKEWED_FRACTION_VERTICAL_GAP,
    OTM_OVERBAR_VERTICAL_GAP, OTM_OVERBAR_RULE_THICKNESS, OTM_OVERBAR_EXTRA_ASCENDER, OTM_UNDERBAR_VERTICAL_GAP,
    OTM_UNDERBAR_RULE_THICKNESS, OTM_UNDERBAR_EXTRA_DESCENDER, OTM_RADICAL_VERTICAL_GAP, OTM_RADICAL_DISPLAY_STYLE_VERTICAL_GAP,
    OTM_RADICAL_RULE_THICKNESS, OTM_RADICAL_EXTRA_ASCENDER, OTM_RADICAL_KERN_BEFORE_DEGREE, OTM_RADICAL_KERN_AFTER_DEGREE,
    OTM_RADICAL_DEGREE_BOTTOM_RAISE_PERCENT,
    OTM_CONSTANT_COUNT,
    OTM_FIRST_FONTDIMEN = 10
};
/* get_ot_math_constant: constant n of the font's MATH table (0 without one) */
int32_t otfont_math_constant(TexState *s, long f, int n);
/* get_ot_math_variant: the glyph of size variant n of glyph g, vertical or horizontal; *advance is its advance in sp, or -1 (and g is
 * returned) when there is no variant n */
uint32_t otfont_math_variant(TexState *s, long f, uint32_t g, unsigned n, bool horiz, int32_t *advance);
/* A part of a glyph assembly (get_ot_assembly_ptr and its ot_part_* accessors), lengths in sp */
typedef struct {
    uint32_t glyph;
    bool extender;
    int32_t start_connector, end_connector, full_advance;
} OtMathPart;
/* The assembly of glyph g, vertical or horizontal: its parts (malloc'd into *parts, bottom or left first) and their number, 0 (and
 * NULL) for none */
unsigned otfont_math_assembly(TexState *s, long f, uint32_t g, bool horiz, OtMathPart **parts);
int32_t otfont_min_connector_overlap(TexState *s, long f);              /* ot_min_connector_overlap */
int32_t otfont_math_italic(TexState *s, long f, uint32_t g);            /* get_ot_math_ital_corr */
/* get_ot_math_kern: the kern between glyph g of font f and the first glyph sg of its sub- or superscript (font sf), the script's
 * baseline shift_scaled below (sub) or above the base's; 0 unless both fonts are native */
int32_t otfont_math_kern(TexState *s, long f, uint32_t g, long sf, uint32_t sg, bool sub, int32_t shift_scaled);
int32_t otfont_math_accent_pos(TexState *s, long f, uint32_t gid);      /* XeTeX's get_ot_math_accent_pos */
int32_t otfont_italic_correction(TexState *s, long f, uint32_t gid);
int32_t otfont_char_italic(TexState *s, long f, uint32_t gid);         /* \fontcharic of a native font */
/* The bytes of the font file and the face index: for the PDF writer (pdfotf.c) */
const uint8_t *otfont_file(TexState *s, long f, size_t *length);
/* The HarfBuzz face of a font (pdfotf.c, the subsetter): owned by the font */
struct hb_face_t *otfont_face(TexState *s, long f);
/* The HarfBuzz font of a native font, one unit to a font unit (pdfotf.c): owned by the font */
struct hb_font_t *otfont_hb_font(const OtFont *o);
unsigned otfont_units(const OtFont *o);      /* the units to the em */

#endif
