/* Unicode documents: the primitives of XeTeX's Unicode core (docs/tex-core-roadmap.md 5.92, stage 1).
 *
 * In a Unicode document (TexState.unicode, decided before the build starts: dockind.c) character codes have 21 bits, input is UTF-8
 * (mouth.c), the names of control sequences are UTF-8 (names.c), and the primitives are XeTeX's (prims.c). This file has XeTeX's own primitives of that core:
 * the code tables beyond TeX's (\Umathcode, \Udelcode, \XeTeXcharclass and their numeric forms), \XeTeXinterchartoks, the math
 * characters of XeTeX's form, \Uchar and \Ucharcat, \XeTeXrevision, and the input encodings. Every table is cells (MATHCODE,
 * DELCODE, CHARCLASS, INTERCHAR), so the recorder tracks them as any other. */
#include "tex.h"
#include "font.h"
#include "native.h"
#include "otfont.h"

#include <string.h>

/* XeTeX's limits on the parts of a math code */
#define MATH_CLASS_MAX 7
#define MATH_FAM_MAX 255

/* The cell of \XeTeXinterchartoks c1 c2. Classes 0..254 have a slot each and the boundary class 4095 the slot 255; another class is
 * an explicit error before this is called (interchar_class). */
static Cell interchar_cell(long c1, long c2) {
    long a = c1;
    long b = c2;
    if (a == CHAR_CLASS_MAX) {
        a = 255;
    }
    if (b == CHAR_CLASS_MAX) {
        b = 255;
    }
    return CELL(REGION_INTERCHAR, (uint32_t)(a * 256 + b));
}

/* The tokens of \XeTeXinterchartoks c1 c2, or NULL when there are none (a class without a slot has none: interchar_class) */
static TokList *interchar_tokens(TexState *s, long c1, long c2) {
    if ((c1 > 254 && c1 != CHAR_CLASS_MAX) || (c2 > 254 && c2 != CHAR_CLASS_MAX)) {
        return NULL;
    }
    Value v = cell_get(s, interchar_cell(c1, c2));
    if (v == 0) {
        return NULL;
    }
    return toktab_get(s, (uint32_t)v);
}

/* The token the main loop has (`token`) put back, and the tokens inserted before it */
static void interchar_insert(TexState *s, Token token, TokList *tokens, bool character) {
    s->cur_tok = token;
    back_input(s);
    if (character) {
        s->input_top->interchar_char = true;
    }
    begin_token_list(s, toklist_retain(tokens), TT_INTER_CHAR);
}

bool xetex_interchar_char(TexState *s, long *prev_class, long *space_class) {
    if (!s->unicode) {
        return false;
    }
    *space_class = (long)cell_get(s, CELL(REGION_CHARCLASS, (uint32_t)s->cur_chr));
    if (cell_get(s, CELL(REGION_INT, INT_XETEXINTERCHARTOKENSTATE)) <= 0 || *space_class == CHAR_CLASS_IGNORED) {
        return false;
    }
    int cmd = s->cur_cmd;
    if (cmd != CAT_LETTER) {
        cmd = CAT_OTHER;
    }
    Token token = TOK_CHAR(cmd, s->cur_chr);
    if (*prev_class == CHAR_CLASS_MAX) {
        /* (a character put back by the tokens of the boundary gets none again: XeTeX's backed_up_char) */
        const InputLevel *top = s->input_top;
        bool put_back = top->kind == LV_TOKENS && top->token_type == TT_BACKED_UP && top->interchar_char;
        if (!put_back) {
            TokList *tokens = interchar_tokens(s, CHAR_CLASS_MAX, *space_class);
            if (tokens != NULL) {
                interchar_insert(s, token, tokens, true);
                return true;
            }
        }
    } else {
        TokList *tokens = interchar_tokens(s, *prev_class, *space_class);
        if (tokens != NULL) {
            interchar_insert(s, token, tokens, true);
            *prev_class = CHAR_CLASS_MAX;
            return true;
        }
    }
    *prev_class = *space_class;
    return false;
}

bool xetex_interchar_post(TexState *s, long *prev_class, long space_class) {
    if (!s->unicode) {
        return false;
    }
    if (cell_get(s, CELL(REGION_INT, INT_XETEXINTERCHARTOKENSTATE)) <= 0 || space_class == CHAR_CLASS_IGNORED ||
        *prev_class == CHAR_CLASS_MAX) {
        return false;
    }
    *prev_class = CHAR_CLASS_MAX;
    TokList *tokens = interchar_tokens(s, space_class, CHAR_CLASS_MAX);
    if (tokens == NULL) {
        return false;
    }
    interchar_insert(s, s->cur_tok, tokens, false);
    return true;
}

static long scan_char_class(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > CHAR_CLASS_IGNORED) {
        print_err(s, "Bad character class");
        int_error(s, v);
        v = 0;
    }
    return v;
}

/* A class for \XeTeXinterchartoks: 0..254, or the boundary class. */
static long interchar_class(TexState *s) {
    long v = scan_char_class(s);
    if (v > 254 && v != CHAR_CLASS_MAX) {
        tex_unsupported(s, "\\XeTeXinterchartoks for character class %ld (classes 0 to 254 and 4095 are implemented)", v);
    }
    return v;
}

long scan_math_class(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > MATH_CLASS_MAX) {
        print_err(s, "Bad math class");
        int_error(s, v);
        v = 0;
    }
    return v;
}

long scan_math_fam(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > MATH_FAM_MAX) {
        print_err(s, "Bad math family");
        int_error(s, v);
        v = 0;
    }
    return v;
}

/* A character code of XeTeX's (0..0x10FFFF), as the third part of \Umathcode and the second of \Udelcode. */
long scan_usv(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > 0x10FFFF) {
        print_err(s, "Bad character code");
        int_error(s, v);
        v = 0;
    }
    return v;
}

/* A math code given as one number, XeTeX's form (\Umathcodenum, \Umathcharnumdef, \Umathcharnum): the bits of a 32-bit number. */
static long scan_math_code_num(TexState *s) {
    long v = scan_int(s);
    long code = (long)((uint32_t)v);
    if (XMATH_CHAR(code) == XMATH_ACTIVE) {
        /* XeTeX's scan_xetex_math_char_int: an active code is "1FFFFF, whatever its class and family */
        if (code != XMATH_ACTIVE) {
            print_err(s, "Bad active XeTeX math code");
            int_error(s, v);
            code = XMATH_ACTIVE;
        }
        return code;
    }
    if (XMATH_CHAR(code) > 0x10FFFF) {
        print_err(s, "Bad XeTeX math character code");
        int_error(s, v);
        code = 0;
    }
    return code;
}

void xetex_assign(TexState *s, bool global) {
    long which = s->cur_chr;
    switch (which) {
    case XC_UMATHCODE: {
        long c = scan_char_num(s);
        scan_optional_equals(s);
        long cls = scan_math_class(s);
        long fam = scan_math_fam(s);
        long chr = scan_usv(s);
        cell_assign(s, CELL(REGION_MATHCODE, c), math_code_store(c, XMATH_MAKE(cls, fam, chr)), global);
        return;
    }
    case XC_UMATHCODENUM: {
        long c = scan_char_num(s);
        scan_optional_equals(s);
        long code = scan_math_code_num(s);
        cell_assign(s, CELL(REGION_MATHCODE, c), math_code_store(c, code), global);
        return;
    }
    case XC_UDELCODE: {
        long c = scan_char_num(s);
        scan_optional_equals(s);
        long fam = scan_math_fam(s);
        long chr = scan_usv(s);
        cell_assign(s, CELL(REGION_DELCODE, c), XDEL_FLAG | (fam << 21) | chr, global);
        return;
    }
    case XC_UDELCODENUM: {
        long c = scan_char_num(s);
        scan_optional_equals(s);
        long v = scan_int(s);
        if (v < 0 || XMATH_CHAR(v) > 0x10FFFF || v >= XDEL_FLAG) {
            print_err(s, "Invalid delcode");
            int_error(s, v);
            v = 0;
        }
        cell_assign(s, CELL(REGION_DELCODE, c), XDEL_FLAG | v, global);
        return;
    }
    case XC_CHARCLASS: {
        long c = scan_char_num(s);
        scan_optional_equals(s);
        long v = scan_char_class(s);
        cell_assign(s, CELL(REGION_CHARCLASS, c), v, global);
        return;
    }
    case XC_INTERCHARTOKS: {
        long c1 = interchar_class(s);
        long c2 = interchar_class(s);
        Cell cell = interchar_cell(c1, c2);
        scan_optional_equals(s);
        TokList *l = scan_toks(s, false, false);
        if (l->length == 0) {
            toklist_release(l);
            cell_assign(s, cell, 0, global);
            return;
        }
        uint32_t index = toktab_intern(s, l);
        cell_assign_ex(s, cell, index, global, true);
        toktab_drop_unheld(s, index);
        return;
    }
    default:
        tex_fatal(s, "This can't happen (xetex_assign)");
    }
}

void xetex_scan_code(TexState *s, long code, int level) {
    if (code == XC_INTERCHARTOKS) {
        /* a token list, as \toks: only where one is wanted (\the, \showthe, the right side of a token assignment) */
        if (level != TOK_VAL) {
            print_err(s, "Missing number, treated as zero");
            back_error_end(s);
            s->cur_val = 0;
            s->cur_val_level = DIMEN_VAL;
            return;
        }
        long c1 = interchar_class(s);
        long c2 = interchar_class(s);
        s->cur_val = (long)cell_get(s, interchar_cell(c1, c2));
        s->cur_val_level = TOK_VAL;
        return;
    }
    switch (code) {
    case XC_UMATHCODE:
    case XC_UMATHCODENUM: {
        long c = scan_char_num(s);
        long value = math_code_load(c, cell_get(s, CELL(REGION_MATHCODE, c)));
        s->cur_val = (long)(int32_t)(uint32_t)value;
        break;
    }
    case XC_UDELCODE:
    case XC_UDELCODENUM: {
        long c = scan_char_num(s);
        long value = (long)cell_get(s, CELL(REGION_DELCODE, c));
        s->cur_val = value;
        break;
    }
    case XC_CHARCLASS: {
        long c = scan_char_num(s);
        s->cur_val = (long)cell_get(s, CELL(REGION_CHARCLASS, c));
        break;
    }
    case XC_INTERCHARTOKS:
    default:
        tex_fatal(s, "This can't happen (xetex_scan_code)");
    }
    s->cur_val_level = INT_VAL;
}

long xetex_math_char(TexState *s, bool one_number) {
    if (!one_number) {
        long cls = scan_math_class(s);
        long fam = scan_math_fam(s);
        long chr = scan_usv(s);
        return XMATH_MAKE(cls, fam, chr);
    }
    return scan_math_code_num(s);
}

/* A name scanned as XeTeX scans the argument of \XeTeXinputencoding: a file name. */
static void scan_encoding_name(TexState *s, StrBuf *out) {
    scan_file_name(s, out);
}

/* Whether a name is one of the spellings of UTF-8 that XeTeX's encoding converter accepts (ICU's aliases of UTF-8; "auto" detects
 * UTF-8 as well for a file without a byte order mark). */
static bool encoding_is_utf8(const StrBuf *name) {
    static const char *const names[] = {"utf8", "UTF8", "utf-8", "UTF-8", "auto"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        size_t n = strlen(names[i]);
        if (name->length == n && memcmp(name->data, names[i], n) == 0) {
            return true;
        }
    }
    return false;
}

static void glyph_command(TexState *s);

void xetex_extension(TexState *s) {
    long which = s->cur_chr;
    switch (which) {
    case XE_INPUTENCODING:
    case XE_DEFAULTENCODING: {
        StrBuf *name = sb_new(s);
        scan_encoding_name(s, name);
        bool ok = encoding_is_utf8(name);
        if (!ok) {
            char text[80];
            size_t n = name->length;
            if (n > 60) {
                n = 60;
            }
            memcpy(text, name->data, n);
            text[n] = 0;
            sb_free(s, name);
            if (which == XE_INPUTENCODING) {
                tex_unsupported(s, "\\XeTeXinputencoding \"%s\" (only UTF-8 input is implemented)", text);
            } else {
                tex_unsupported(s, "\\XeTeXdefaultencoding \"%s\" (only UTF-8 input is implemented)", text);
            }
            return;
        }
        sb_free(s, name);
        return;
    }
    case XE_LINEBREAKLOCALE: {
        StrBuf *name = sb_new(s);
        scan_file_name(s, name);
        bool empty = name->length == 0;
        sb_free(s, name);
        if (!empty) {
            tex_unsupported(s, "\\XeTeXlinebreaklocale (line breaking of scripts without spaces is not implemented)");
        }
        return;
    }
    case XE_GLYPH:
        glyph_command(s);
        return;
    case XE_PICFILE:
    case XE_PDFFILE:
        if (abs(s->mode) == VMODE_ID) {
            /* (XeTeX's picture is a whatsit, which a vertical list takes without interline glue and which leaves \prevdepth;
             * NuTeX's is a rule, which would not) */
            tex_unsupported(s, "\\XeTeXpicfile and \\XeTeXpdffile in vertical mode");
            return;
        }
        xetex_picture_command(s, which == XE_PDFFILE);
        return;
    default:
        tex_fatal(s, "This can't happen (xetex_extension)");
    }
}

/* ---- the queries of a font (XeTeX's last_item and convert codes for fonts) ---- */

/* XeTeX's not_native_font_error and not_ot_font_error */
static void font_kind_error(TexState *s, int cmd, long chr, long f, const char *what) {
    print_err(s, "Cannot use ");
    print_cmd_chr(s, cmd, chr);
    print_str(s, " with ");
    const char *name = s->fonts[f]->name;
    print_text_codes(s, (const uint8_t *)name, strlen(name));
    print_str(s, what);
    error_end(s);
}

static void not_native_font_error(TexState *s, int cmd, long chr, long f) {
    font_kind_error(s, cmd, chr, f, "; not a native platform font");
}

static void not_ot_font_error(TexState *s, int cmd, long chr, long f) {
    font_kind_error(s, cmd, chr, f, "; not an OpenType Layout font");
}

/* A value scanned as a tag or index for the OpenType queries: XeTeX passes it on as a 32-bit unsigned number */
static uint32_t scan_u32(TexState *s) {
    long v = scan_int(s);
    return (uint32_t)v;
}

void xetex_last_item(TexState *s, int code) {
    switch (code) {
    case LI_XETEXCOUNTGLYPHS: {
        scan_font_ident(s);
        long f = s->cur_val;
        s->cur_val = 0;
        if (font_is_native(s, f)) {
            s->cur_val = (long)otfont_glyph_count(s, f);
        }
        return;
    }
    case LI_XETEXFONTTYPE: {
        scan_font_ident(s);
        long f = s->cur_val;
        s->cur_val = 0;
        if (font_is_native(s, f)) {
            s->cur_val = 2;                         /* (an OpenType font: XeTeX's AAT and Graphite fonts are 1 and 3) */
        }
        return;
    }
    case LI_XETEXFIRSTFONTCHAR:
    case LI_XETEXLASTFONTCHAR: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (font_is_native(s, f)) {
            if (code == LI_XETEXFIRSTFONTCHAR) {
                s->cur_val = (long)otfont_first_char(s, f);
            } else {
                s->cur_val = (long)otfont_last_char(s, f);
            }
            return;
        }
        if (code == LI_XETEXFIRSTFONTCHAR) {
            s->cur_val = s->fonts[f]->bc;
        } else {
            s->cur_val = s->fonts[f]->ec;
        }
        return;
    }
    case LI_XETEXOTCOUNTSCRIPTS: {
        scan_font_ident(s);
        long f = s->cur_val;
        s->cur_val = 0;
        if (font_is_native(s, f)) {
            s->cur_val = (long)otfont_count_scripts(s, f);
        }
        return;
    }
    case LI_XETEXOTCOUNTLANGUAGES:
    case LI_XETEXOTSCRIPTTAG: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (!font_is_native(s, f)) {
            not_ot_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = -1;
            return;
        }
        uint32_t a = scan_u32(s);
        if (code == LI_XETEXOTCOUNTLANGUAGES) {
            s->cur_val = (long)otfont_count_languages(s, f, a);
        } else {
            s->cur_val = (long)otfont_script_tag(s, f, a);
        }
        return;
    }
    case LI_XETEXOTCOUNTFEATURES:
    case LI_XETEXOTLANGUAGETAG: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (!font_is_native(s, f)) {
            not_ot_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = -1;
            return;
        }
        uint32_t a = scan_u32(s);
        uint32_t b = scan_u32(s);
        if (code == LI_XETEXOTCOUNTFEATURES) {
            s->cur_val = (long)otfont_count_features(s, f, a, b);
        } else {
            s->cur_val = (long)otfont_language_tag(s, f, a, b);
        }
        return;
    }
    case LI_XETEXOTFEATURETAG: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (!font_is_native(s, f)) {
            not_ot_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = -1;
            return;
        }
        uint32_t a = scan_u32(s);
        uint32_t b = scan_u32(s);
        uint32_t c = scan_u32(s);
        s->cur_val = (long)otfont_feature_tag(s, f, a, b, c);
        return;
    }
    case LI_XETEXCHARGLYPH: {
        long f = cur_font(s);
        if (!font_is_native(s, f)) {
            not_native_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = 0;
            return;
        }
        long c = scan_int(s);
        s->cur_val = 0;
        if (c >= 0 && c <= 0x10FFFF) {
            s->cur_val = (long)otfont_char_glyph(s, f, (uint32_t)c);
        }
        return;
    }
    case LI_XETEXGLYPHINDEX: {
        long f = cur_font(s);
        if (!font_is_native(s, f)) {
            not_native_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = 0;
            return;
        }
        StrBuf *name = sb_new(s);
        scan_file_name(s, name);
        s->cur_val = (long)otfont_glyph_by_name(s, f, (const char *)name->data, name->length);
        sb_free(s, name);
        return;
    }
    case LI_XETEXGLYPHBOUNDS: {
        long f = cur_font(s);
        if (!font_is_native(s, f)) {
            not_native_font_error(s, CMD_LAST_ITEM, code, f);
            s->cur_val = 0;
            return;
        }
        long edge = scan_int(s);
        if (edge < 1 || edge > 4) {
            print_err(s, "\\\\XeTeXglyphbounds requires an edge index from 1 to 4;");
            print_nl(s, "I don't know anything about edge ");
            print_int(s, edge);
            error_end(s);
            s->cur_val = 0;
            return;
        }
        long gid = scan_int(s);
        s->cur_val = 0;
        if (gid >= 0 && gid < (long)otfont_glyph_count(s, f)) {
            s->cur_val = (long)otfont_glyph_bounds(s, f, (uint32_t)gid, (int)edge);
        }
        return;
    }
    default:
        tex_fatal(s, "This can't happen (xetex_last_item)");
    }
}

/* \XeTeXglyph: a native glyph node in the current font (XeTeX's "Implement \XeTeXglyph") */
static void glyph_command(TexState *s) {
    int am = abs(s->mode);
    if (am == VMODE_ID) {
        back_input(s);
        new_graf(s, true);
        return;
    }
    if (am == MMODE_ID) {
        report_illegal_case(s);
        return;
    }
    long f = cur_font(s);
    if (!font_is_native(s, f)) {
        not_native_font_error(s, CMD_XETEX_EXT, XE_GLYPH, f);
        return;
    }
    long gid = scan_int(s);
    if (gid < 0 || gid > 65535) {
        print_err(s, "Bad glyph number");
        int_error(s, gid);
        gid = 0;
    }
    tail_append(s, native_glyph_new(s, f, (uint32_t)gid));
}

/* \Ucharcat's categories: those a character token can have (XeTeX's is_valid_cat: not 0, 5, 9, 14, 15) */
static bool ucharcat_valid(long cat) {
    switch (cat) {
    case CAT_LEFT_BRACE:
    case CAT_RIGHT_BRACE:
    case CAT_MATH_SHIFT:
    case CAT_TAB_MARK:
    case CAT_MAC_PARAM:
    case CAT_SUP_MARK:
    case CAT_SUB_MARK:
    case CAT_SPACER:
    case CAT_LETTER:
    case CAT_OTHER:
    case CAT_ACTIVE:
        return true;
    default:
        return false;
    }
}

bool xetex_convert(TexState *s, int code) {
    switch (code) {
    case CONV_XETEXREVISION: {
        StrBuf *out = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = out;
        print_str(s, ".999998");
        s->capture = saved;
        TokList *l = str_toks(s, out);
        sb_free(s, out);
        ins_list(s, l);
        return true;
    }
    case CONV_UCHAR:
    case CONV_UCHARCAT: {
        long c = scan_usv(s);
        long cat = CAT_OTHER;
        if (code == CONV_UCHARCAT) {
            cat = scan_int(s);
            if (!ucharcat_valid(cat)) {
                print_err(s, "Invalid code");
                int_error(s, cat);
                cat = CAT_OTHER;
            }
        } else if (c == ' ') {
            cat = CAT_SPACER;
        }
        Token t;
        if (cat == CAT_ACTIVE) {
            t = TOK_CS(name_active(&s->names, (uint32_t)c));
        } else {
            t = TOK_CHAR(cat, c);
        }
        ins_list(s, toklist_new(&t, 1));
        return true;
    }
    case CONV_XETEXGLYPHNAME: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (!font_is_native(s, f)) {
            not_native_font_error(s, CMD_CONVERT, code, f);
            return true;
        }
        long gid = scan_int(s);
        char name[256];
        bool named = false;
        if (gid >= 0 && gid <= 65535) {
            named = otfont_glyph_name(s, f, (uint32_t)gid, name, sizeof name);
        }
        if (!named) {
            return true;
        }
        StrBuf *out = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = out;
        print_str(s, name);
        s->capture = saved;
        TokList *l = str_toks(s, out);
        sb_free(s, out);
        ins_list(s, l);
        return true;
    }
    default:
        return false;
    }
}
