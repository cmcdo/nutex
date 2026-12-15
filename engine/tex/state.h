/* TeX core: cells, accessors and the interpreter state (docs/tex-core-roadmap.md, 4.3 and 5).
 *
 * Every piece of semantic interpreter state is a cell reached only through
 * cell_get/cell_set. Nothing outside this header and state.c touches the region arrays.
 * The tracking hooks are empty stubs until M3. */
#ifndef NUTEX_TEX_STATE_H
#define NUTEX_TEX_STATE_H

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "names.h"
#include "node.h"
#include "params.h"
#include "toks.h"
#include "util.h"
#include "xalloc.h"

/* A cell address: region in the high 8 bits, index in the low 24. */
typedef uint32_t Cell;
typedef int64_t Value;

typedef enum {
    REGION_MEANING, REGION_INT, REGION_DIMEN, REGION_GLUE, REGION_MUGLUE, REGION_TOKS,
    REGION_COUNT, REGION_DIMENREG, REGION_SKIP, REGION_MUSKIP, REGION_TOKSREG, REGION_BOX,
    REGION_CATCODE, REGION_LCCODE, REGION_UCCODE, REGION_SFCODE, REGION_MATHCODE, REGION_DELCODE,
    REGION_FONTSEL, REGION_FONTPAR, REGION_HYPH, REGION_STREAM, REGION_PSEUDO, REGION_FILE, REGION_FONTBIG, REGION_VFILE,
    REGION_FONTCODE, REGION_FONTEF, REGION_FONTEXP,
    REGION_LINE,        /* cell = the id of a line mark, value = the number of its root-file line in this build, 0 when the line is gone
                           (docs/tex-core-roadmap.md 5.27; set by record.c at the start of a build, never by a unit) */
    REGION_CHARCLASS,   /* a Unicode document: \XeTeXcharclass of each character (5.92) */
    REGION_INTERCHAR,   /* a Unicode document: \XeTeXinterchartoks of each pair of classes, a token list (xetex.c, interchar_cell) */
    REGION_CPCODE,      /* a Unicode document: XeTeX's \lpcode and \rpcode of the glyphs of native fonts (pdfexp.c, cp_cell) */
    REGION_COUNT_
} CellRegion;

#define CELL(region, index) ((Cell)(((uint32_t)(region) << 24) | ((uint32_t)(index) & 0xFFFFFFu)))
#define CELL_REGION(cell) ((CellRegion)((cell) >> 24))
#define CELL_INDEX(cell) ((cell) & 0xFFFFFFu)

/* Tracking (roadmap 5.2). Every region carries two stamp arrays holding the serial of the last
 * unit that read or wrote the cell; an access whose stamp is current costs one compare, and the
 * first access in a unit takes the slow path in record.c. Compiling with NUTEX_NO_TRACKING
 * removes the stamps (and with them recording), for the overhead measurement of roadmap 6.7. */

/* Named parameter indices: INT_TOLERANCE, DIMEN_HSIZE, GLUE_BASELINESKIP, MUGLUE_THINMUSKIP,
 * TOKS_EVERYPAR, and so on, generated from params.h. */
#define E_INT(id, name, def, set) INT_##id,
#define E_DIMEN(id, name, def, set) DIMEN_##id,
#define E_GLUE(id, name, def, set) GLUE_##id,
#define E_MUGLUE(id, name, def, set) MUGLUE_##id,
#define E_TOKS(id, name, def, set) TOKS_##id,
enum { INT_PARAMS(E_INT) INT_PAR_COUNT };
enum { DIMEN_PARAMS(E_DIMEN) DIMEN_PAR_COUNT };
enum { GLUE_PARAMS(E_GLUE) GLUE_PAR_COUNT };
enum { MUGLUE_PARAMS(E_MUGLUE) MUGLUE_PAR_COUNT };
enum { TOKS_PARAMS(E_TOKS) TOKS_PAR_COUNT };

/* MEANING cells pack a command code, flags and an operand. A zero cell is an undefined
 * control sequence, which is why CMD_UNDEFINED is 0. The operand is 48 bits wide. */
/* The operand may be negative; shift it as unsigned so the result is defined. */
#define MEANING_MAKE(cmd, operand) ((Value)(cmd) | (Value)((uint64_t)(int64_t)(operand) << 16))
#define MEANING_CMD(v) ((int)((v) & 0xFF))
#define MEANING_OPERAND(v) ((Value)((v) >> 16))


/* Command codes. Character tokens use their category code (1..13) as their command;
 * control-sequence commands start at 16; expandable commands start at CMD_EXPANDABLE_BASE. */
enum {
    CMD_UNDEFINED = 0,
    CAT_LEFT_BRACE = 1, CAT_RIGHT_BRACE, CAT_MATH_SHIFT, CAT_TAB_MARK, CAT_CAR_RET,
    CAT_MAC_PARAM, CAT_SUP_MARK, CAT_SUB_MARK, CAT_IGNORE, CAT_SPACER, CAT_LETTER,
    CAT_OTHER, CAT_ACTIVE, CAT_COMMENT, CAT_INVALID,
    CMD_RELAX = 16, CMD_PAR_END, CMD_STOP, CMD_DEF_CODE, CMD_DEF_FAMILY,
    CMD_ASSIGN_INT, CMD_ASSIGN_DIMEN, CMD_ASSIGN_GLUE, CMD_ASSIGN_MU_GLUE, CMD_ASSIGN_TOKS,
    CMD_REGISTER, CMD_TOKS_REGISTER, CMD_SHORTHAND_DEF, CMD_CHAR_GIVEN, CMD_MATH_GIVEN,
    CMD_DEF, CMD_PREFIX, CMD_LET, CMD_ARITH, CMD_AFTER_ASSIGNMENT, CMD_AFTER_GROUP,
    CMD_BEGIN_GROUP, CMD_END_GROUP, CMD_IGNORE_SPACES, CMD_MESSAGE, CMD_SET_INTERACTION,
    CMD_SHOW, CMD_EXTENSION, CMD_IN_STREAM, CMD_READ_TO_CS, CMD_SET_FONT,
    CMD_SET_AUX, CMD_SET_PREV_GRAF, CMD_SET_PAGE_DIMEN, CMD_SET_PAGE_INT, CMD_SET_BOX_DIMEN,
    CMD_SET_SHAPE, CMD_LAST_ITEM, CMD_ASSIGN_FONT_DIMEN, CMD_ASSIGN_FONT_INT, CMD_CASE_SHIFT,
    CMD_SET_BOX, CMD_UNIMPLEMENTED, CMD_HYPH_DATA, CMD_END_CS_NAME, CMD_NOP_PDF,
    CMD_DEF_FONT,
    CMD_XETEX_CODE,     /* Unicode documents (xetex.c, docs/tex-core-roadmap.md 5.92): the code tables and \XeTeXinterchartoks, assignments;
                           next to the other assignments, so that is_assignment_cmd tests one word of bits */
    CMD_HSKIP, CMD_VSKIP, CMD_KERN, CMD_HRULE, CMD_VRULE, CMD_MAKE_BOX, CMD_HMOVE, CMD_VMOVE,
    CMD_LEADER_SHIP, CMD_BREAK_PENALTY, CMD_REMOVE_ITEM, CMD_UN_HBOX, CMD_UN_VBOX, CMD_MARK, CMD_INSERT,
    CMD_VADJUST, CMD_ITAL_CORR, CMD_ACCENT, CMD_DISCRETIONARY, CMD_CHAR_NUM, CMD_NO_BOUNDARY, CMD_EX_SPACE, CMD_START_PAR,
    /* Unicode documents (xetex.c, docs/tex-core-roadmap.md 5.92): a math character given by \Umathchardef (its operand the code in XeTeX's
     * form); \Umathchar and \Umathcharnum; and the commands that are no assignment (\XeTeXinputencoding, \XeTeXglyph, \XeTeXpicfile, ...) */
    CMD_XETEX_MATH_GIVEN, CMD_XETEX_MATH_CHAR, CMD_XETEX_EXT,
    CMD_EXPANDABLE_BASE = 200,
    CMD_INPUT = 200, CMD_TOP_BOT_MARK, CMD_EXPAND_AFTER, CMD_NO_EXPAND, CMD_CSNAME, CMD_CONVERT,
    CMD_THE, CMD_IF_TEST, CMD_FI_OR_ELSE, CMD_CALL, CMD_LONG_CALL, CMD_OUTER_CALL, CMD_LONG_OUTER_CALL
};

/* Math commands (M6), numbered apart from the enum above so that other blocks of command codes do not collide. */
enum {
    CMD_MATH_CHAR_NUM = 150, CMD_DELIM_NUM, CMD_MATH_COMP, CMD_LIMIT_SWITCH, CMD_ABOVE, CMD_LEFT_RIGHT, CMD_MATH_STYLE,
    CMD_MATH_CHOICE, CMD_NON_SCRIPT, CMD_VCENTER, CMD_MATH_ACCENT, CMD_RADICAL, CMD_EQ_NO, CMD_MSKIP, CMD_MKERN
};
/* Alignments (M7). \cr and \crcr are CAT_CAR_RET with these operands, \span is CAT_TAB_MARK with SPAN_CODE (as in TeX);
 * the end of an alignment template is CMD_ENDV (TeX's endv, which shares its number with category 9, since no token of
 * that category ever reaches the main loop) when it is read, and CMD_END_TEMPLATE (an outer command above the macro
 * commands) as it sits in the template. */
enum { CMD_HALIGN = 170, CMD_VALIGN, CMD_NO_ALIGN, CMD_OMIT };
enum { CMD_END_TEMPLATE = CMD_LONG_OUTER_CALL + 1, CMD_ENDV = CAT_IGNORE };
enum { SPAN_CODE = 256, CR_CODE = 257, CR_CR_CODE = 258 };

/* Value levels, as in TeX. */
enum { INT_VAL, DIMEN_VAL, GLUE_VAL, MU_VAL, IDENT_VAL, TOK_VAL };

/* PSEUDO cells: semantic state that is not a table entry (roadmap 5.6). */
enum {
    PS_INTERACTION, PS_DEADCYCLES, PS_INSERTPENALTIES, PS_PREVGRAF, PS_PREVDEPTH, PS_BADNESS,
    PS_PARSHAPE, PS_RANDOM_SEED, PS_CLOCK_BASE, PS_MAG_SET, PS_INTERLINEPENALTIES, PS_CLUBPENALTIES,
    PS_WIDOWPENALTIES, PS_DISPLAYWIDOWPENALTIES, PS_SHOWN_MODE, PS_VFILE_DIR,
    PS_CONTRIB,                 /* the outer vertical list, TeX's contribution list: a box-table entry holding a vlist, or 0 */
    PS_FONT_PTR,                /* fonts loaded so far in this timeline (TeX's font_ptr); FONTSEL cells 64+k name them */
    PS_LAST_GLUE, PS_LAST_PENALTY, PS_LAST_KERN, PS_LAST_NODE_TYPE,   /* what the (not yet built) page builder last took */
    PS_TRIE_READY,              /* TeX's not trie_not_ready: a paragraph has needed the hyphenation trie (hyph.c) */
    /* The paragraph a checkpoint is taken inside (roadmap 5.89): 0 at a checkpoint in outer vertical mode; at one inside the outer
     * paragraph, after a display or \noindent, PARA_OPEN, or PARA_IGNORING when \ignorespaces is still dropping spaces. The others
     * are the fields of that empty horizontal list (NestFrame), all 0 when PS_PARA is: its \spacefactor, clang, the language and
     * \lefthyphenmin and \righthyphenmin it began with, and how many lines of its file lie between the line it began on (mode_line)
     * and the checkpoint's, so that the number moves with its line. Written only at checkpoints, read where a unit begins (record.c,
     * outer_par_store and outer_par_resume). */
    PS_PARA, PS_PARA_SF, PS_PARA_CLANG, PS_PARA_LANG, PS_PARA_LHYF, PS_PARA_RHYF, PS_PARA_LINES,
    PS_PAGE_SO_FAR, PS_PSEUDO_COUNT = PS_PAGE_SO_FAR + 8
};
enum { PARA_CLOSED, PARA_OPEN, PARA_IGNORING };    /* the values of PS_PARA */
/* Pages (M8), in a block of their own (docs/tex-core-roadmap.md 5.14). Every piece of page-builder state that crosses a command is
 * one of these cells; lists are vlists in the box table, the insertion records a token list in the same table. Mark cells
 * (PS_MARK_BASE + 5*class + k) hold a token-list index plus one, so that 0 is TeX's null and an empty mark is 1. */
enum {
    PS_PAGE_LIST = PS_PSEUDO_COUNT,   /* the current page (TeX's link(page_head)): a vlist in the box table, or 0 */
    PS_PAGE_CONTENTS,                 /* empty 0, inserts_only 1, box_there 2 */
    PS_PAGE_MAX_DEPTH,
    PS_BEST_PAGE_BREAK,               /* index + 1 of the best break node in the page list, 0 = null */
    PS_LEAST_PAGE_COST, PS_BEST_SIZE,
    PS_PAGE_INS,                      /* the page insertion records (TeX's page_ins_head list) as an interned token list */
    PS_OUTPUT_ACTIVE,
    PS_PAGE_DISC, PS_SPLIT_DISC,      /* e-TeX's page_disc and split_disc (\pagediscards, \splitdiscards): vlists, or 0 */
    PS_TOTAL_PAGES,                   /* TeX's total_pages: pages shipped so far */
    PS_MARK_MAX,                      /* the highest mark class used so far */
    PS_MAP_LOADED,                    /* 1 once pdftex.map has been read (when the first glyph is put on a page, or at the first \\pdfmapfile
                                         or \\pdfmapline), 2 when a \\pdfmapfile or \\pdfmapline without a prefix came first: it is never read */
    PS_PDF_MINOR,                     /* \\pdfminorversion of the first page shipped, plus one (0 = no page yet): it may not change afterwards */
    PS_FONTBIG_TOP,                   /* next free cell of the FONTBIG region (\\fontdimen parameters beyond FP_MAXPARAM, expl3's intarrays) */
    PS_RANDOM_READY,                  /* the random generator has been started (from PS_RANDOM_SEED) */
    PS_CLOCK_TICKS,                   /* the deterministic clock: one tick per reading of \\pdfelapsedtime */
    PS_RANDOM_STATE,                  /* 55 delivery-order random values, then the next position (0..55); all tracked */
    PS_PDF_FIRST = PS_RANDOM_STATE + 56,
    /* M11: pdfTeX's counters and "last" values (pdfext.c); \pdflastobj and its relatives read them */
    PS_CSTACK_COUNT = PS_PDF_FIRST,   /* colour stacks made by \pdfcolorstackinit (stack 0 always exists) */
    PS_OBJPTR,                        /* object numbers pdfTeX has handed out so far, but for its object streams (pdfext.c, "object
                                         numbers"): a relative cell (cell_relative) */
    PS_OBJSTM_OBJS,                   /* objects pdfTeX has put into object streams so far: one /ObjStm number per hundred (relative) */
    PS_OBJCOMPRESS,                   /* pdfTeX's fixed_pdf_objcompresslevel plus one, once fixed (check_pdfversion); 0 before */
    PS_TGROUP,                        /* 1 once pdfTeX has written the transparency group for PNG images (its number: PS_PNGGROUP) */
    PS_LASTOBJ, PS_LASTXFORM, PS_LASTXIMAGE, PS_LASTXIMAGEPAGES, PS_LASTANNOT, PS_LASTXPOS, PS_LASTYPOS, PS_LASTLINK,
    PS_LASTXIMAGECOLORDEPTH, PS_RETVAL,
    PS_BADFONT,                       /* the font (id + 1) without an outline that a page used first latest: the job ends with an error naming it (pdfout.c) */
    PS_PKRES,                         /* pdfTeX's fixed_pk_resolution: \\pdfpkresolution as the first box was shipped, 72..8000; 0 before */
    PS_LASTMATCH,                     /* the groups of the last \\pdfmatch (identity table) */
    PS_LINKTOP,                       /* the open links (\\pdfstartlink without its \\pdfendlink): a chain of the identity table, from page to page */
    PS_PDF_USED_TOP,                  /* the font (id + 1) that a page used first latest, of every font (FX_PDF_USED); 0 before any */
    PS_PNGGROUP,                      /* the object number of pdfTeX's transparency group for PNG files with an alpha channel; 0 before one is read */
    PS_SHIPCARRY,                     /* what pdfTeX keeps from one shipout to the next: the \\pdfsetmatrix stack, the last
                                       * rectangle it transformed, \\pdfrunninglinkoff (page.c, identity table) */
    PS_CPCODE_TOP,                    /* cells of the CPCODE region handed out so far (pdfexp.c, cp_cell) */
    PS_MATH_CUR_F,                    /* XeTeX's cur_f, the font of the math character fetched last: a global that one formula leaves to
                                       * the next, which reads it when it needs it before fetching (mlist.c; Unicode documents only) */
    PS_PDF_LAST_,
    PS_PSEUDO_TOTAL = PS_PDF_FIRST + 32
};
/* + n (less than PS_FORM_LIMIT): the attr and resources of form n while it waits to be shipped, an identity id (0: none; its box is the
 * cell FORM_BOX_CELL(n)) */
#define PS_FORMTEXT_BASE (1u << 20)
#define PS_FORM_LIMIT (1u << 20)
/* The box of form n while it waits to be shipped (pdfTeX ships a form when the first page that uses it is shipped: page.c, ship_xform),
 * void once shipped: a cell of the box region far above the box registers, so that it holds its box as they do. */
#define FORM_BOX_BASE (1u << 16)
#define FORM_BOX_CELL(n) CELL(REGION_BOX, FORM_BOX_BASE + (uint32_t)(n))
#define PS_PAGEDONE_BASE ((1u << 17) + (1u << 16)) /* + n: 1 once page n has an object number, given or reserved (pdfext.c) */
#define PS_XOBJDIM_BASE (1u << 21)  /* + 3n, 3n + 1, 3n + 2 (n less than 2^20): what \\pdfrefxform and \\pdfrefximage take from form or image n
                                       (pdfext.c, xobject_dims_write) */
/* + bucket (less than PS_DESTSEEN_BUCKETS): the identity chain of the destinations already shipped whose identifier hashes to that
 * bucket; first occurrence wins. One chain per bucket, so that whether one identifier was shipped is a read of its bucket only, not of
 * every destination shipped before it (docs/tex-core-roadmap.md 5.35) */
#define PS_DESTSEEN_BASE ((1u << 18) + (1u << 17) + (1u << 16))     /* (above the cells of PS_DESTOBJ_BASE, below PS_IMGWRITTEN_BASE) */
#define PS_DESTSEEN_BUCKETS (1u << 12)
/* + bucket (less than PS_MAPSEEN_BUCKETS): the identity chain of the TFM names that \\pdfmapfile and \\pdfmapline gave an entry or
 * took one from, by the hash of the name, newest first; the flags of a node are 1 when the name has an entry then (pdfout.c,
 * pdf_map_accept) */
#define PS_MAPSEEN_BASE (PS_DESTSEEN_BASE + PS_DESTSEEN_BUCKETS)
#define PS_MAPSEEN_BUCKETS (1u << 10)
/* + bucket: the same for the destination identifiers that have an object number (pdfTeX's get_obj for a destination: when a link, an
 * outline or the catalog refers to it, or when it is shipped), and for the font descriptors of fonts replaced in included PDFs */
#define PS_DESTNUM_BASE (PS_MAPSEEN_BASE + PS_MAPSEEN_BUCKETS)
/* + bucket (less than PS_PDFDOC_BUCKETS): the PDF files of images, by a hash of their names (pdfext.c, "files of PDF images") */
#define PS_PDFDOC_BASE (PS_DESTNUM_BASE + PS_DESTSEEN_BUCKETS)
#define PS_PDFDOC_BUCKETS 256u
/* + bucket (less than PS_DVNAMED_BUCKETS): xdvipdfmx's named objects of a Unicode document (pdf:obj, pdf:stream, pdf:bxobj, the
 * references to one not made yet), by a hash of the name: the identity chain of their states, newest first (pdfext.c, "named objects
 * of xdvipdfmx") */
#define PS_DVNAMED_BASE (PS_PDFDOC_BASE + PS_PDFDOC_BUCKETS)
#define PS_DVNAMED_BUCKETS 1024u
#define PDFDOC_OBJECTS_MAX (1u << 24)   /* the objects an image of a PDF file may copy */
#define PS_IMGWRITTEN_BASE (1u << 19) /* + n: image object n's state of writing (page.c, IMGW_*): written (the log says so the first time),
                                         its PDF page group inline or the number of its group object, the number made for its group */
#define PS_IMG_LIMIT (1u << 19)
#define PS_PAGEOBJ_BASE (1u << 17)   /* + n: the object number reserved for page n */
#define PS_DESTOBJ_BASE (1u << 18)   /* + id + 65536: the object number reserved for numbered destination id */
#define PS_CSTACK_BASE (1u << 16)    /* cells 2n and 2n+1 from here: the initial and the current node of colour stack n (identity table, hyph.c) */
#define PS_CSTACK_END (3u << 15)     /* (the colour stacks' cells end below this) */
#define PS_MARK_BASE 4096
enum { MARK_TOP, MARK_FIRST, MARK_BOT, MARK_SPLIT_FIRST, MARK_SPLIT_BOT };
#define MARK_CELL(cls, k) CELL(REGION_PSEUDO, PS_MARK_BASE + 5 * (uint32_t)(cls) + (uint32_t)(k))
/* PSEUDO cells that hold an entry of the box table (a list or a token list) directly, or one plus an entry (marks). */
static inline bool ps_holds_table_entry(uint32_t which) {
    return which == PS_PARSHAPE || which == PS_CONTRIB || (which >= PS_INTERLINEPENALTIES && which <= PS_DISPLAYWIDOWPENALTIES) ||
           which == PS_PAGE_LIST || which == PS_PAGE_INS || which == PS_PAGE_DISC || which == PS_SPLIT_DISC;
}
/* PS_PAGE_INS holds a value list (TOKLIST_VALUES) of this many words per insertion record (page.c, PageIns) */
#define PAGE_INS_WORDS 7
/* PSEUDO cells whose table entry is a list of values (TOKLIST_VALUES), not tokens: the shape and penalty arrays, the insertion
 * records. */
static inline bool ps_holds_value_list(uint32_t which) {
    if (which == PS_PARSHAPE || which == PS_PAGE_INS) {
        return true;
    }
    return which >= PS_INTERLINEPENALTIES && which <= PS_DISPLAYWIDOWPENALTIES;
}
/* Cells whose writes are relative: a unit adds to them without reading them, so a replay adds the same amount to the value it finds
 * (record.c, rec_fold): the content of a virtual file (bytes appended) and pdfTeX's object counters (pdfext.c, pdf_objects_add). */
static inline bool cell_relative(Cell cell) {
    if (CELL_REGION(cell) == REGION_VFILE) {
        return true;
    }
    if (CELL_REGION(cell) != REGION_PSEUDO) {
        return false;
    }
    return CELL_INDEX(cell) == PS_OBJPTR || CELL_INDEX(cell) == PS_OBJSTM_OBJS;
}
/* PS_LASTLINK after a \pdfstartlink that has no object number yet (pdfext.c, pdf_last_link) */
#define LASTLINK_UNNUMBERED ((Value)-1)
/* PS_LASTANNOT after a \pdfannot that has no object number yet (pdfext.c, pdf_last_annot) */
#define LASTANNOT_UNNUMBERED ((Value)-1)
#define INTERACTION(s) ((int)cell_get((s), CELL(REGION_PSEUDO, PS_INTERACTION)))

enum { BATCH_MODE, NONSTOP_MODE, SCROLL_MODE, ERROR_STOP_MODE };

/* Group codes (e-TeX numbering). */
enum { BOTTOM_LEVEL = 0, SIMPLE_GROUP = 1, HBOX_GROUP, ADJUSTED_HBOX_GROUP, VBOX_GROUP, VTOP_GROUP, ALIGN_GROUP,
       NO_ALIGN_GROUP, OUTPUT_GROUP, MATH_GROUP, DISC_GROUP, INSERT_GROUP, VCENTER_GROUP, MATH_CHOICE_GROUP,
       SEMI_SIMPLE_GROUP, MATH_SHIFT_GROUP, MATH_LEFT_GROUP };

/* FONTPAR cells: font f has FP_STRIDE cells, n = 1..FP_MAXPARAM the \fontdimen parameters. */
#define FP_STRIDE 2048
#define FP_COUNT 0              /* font_params: how many \fontdimen parameters the font has */
#define FP_MAXPARAM 2040
#define FP_BIGBASE 2041         /* first FONTBIG cell of this font's parameters FP_MAXPARAM+1.., plus one; 0 = none */
#define FP_IDTEXT 2044          /* index into the table of font identifier texts (TeX's font_id_text) */
#define FP_HYPHEN 2046
#define FP_SKEW 2047
#define FONTPAR_CELL(f, n) CELL(REGION_FONTPAR, (uint32_t)(f) * FP_STRIDE + (uint32_t)(n))
#define FONTBIG_MAX 0xFF0000u
/* pdfTeX's per-font tables (M11, docs/tex-core-roadmap.md 5.19). REGION_FONTCODE: cell f*2048 + kind*256 + c holds \lpcode,
 * \rpcode, \knbscode, \stbscode, \shbscode, \knbccode, \knaccode (kinds below; 0 by default) and, as kind FC_TAGCLR, 1 once
 * \tagcode has cleared the tag of the character. REGION_FONTEF: cell f*256 + c is \efcode (1000 by default). REGION_FONTEXP:
 * cell f*16 + k are the \pdffontexpand data and the other per-font switches. */
enum { FC_LP, FC_RP, FC_KNBS, FC_STBS, FC_SHBS, FC_KNBC, FC_KNAC, FC_TAGCLR };
#define FONTCODE_CELL(f, kind, c) CELL(REGION_FONTCODE, (uint32_t)(f) * 2048u + (uint32_t)(kind) * 256u + (uint32_t)(c))
#define FONTEF_CELL(f, c) CELL(REGION_FONTEF, (uint32_t)(f) * 256u + (uint32_t)(c))
/* FX_NOLIG: 1 after \\pdfnoligatures, 2 once a \\tagcode took the program of some characters away (a character is looked up only then).
 * FX_PDF_USED: nonzero once a shipped page or form put a character of the font, pdfTeX's font_used (pdfout.c, pdf_font_first_use):
 * 1 + the font (id + 1) used first before it, or 1 for the first, so that the used fonts are a chain from PS_PDF_USED_TOP.
 * FX_PDF_PK: for a font that pdftex.map does not name, the resolution of the PK file found or made for it when a page first put one
 * of its characters (a Type 3 font, pdfpk.h), else 0. Cells 8 and 9 are font.c's (FX_CLAIMED, FX_OWNER). */
/* FX_CP_BASE (a native font of a Unicode document): 1 + the first cell of the font's block of the CPCODE region, 0 before its first
 * \\lpcode or \\rpcode; the block holds the left codes of its glyphs, then the right ones (pdfexp.c, cp_cell). */
enum { FX_STRETCH, FX_SHRINK, FX_STEP, FX_AUTO, FX_NOLIG, FX_PDF_USED, FX_PDF_PK, FX_CP_BASE = 10 };
#define CPCODE_MAX 0xFFFFFFu      /* the cells of the CPCODE region */
#define FONTEXP_CELL(f, k) CELL(REGION_FONTEXP, (uint32_t)(f) * 16u + (uint32_t)(k))
#define FONTSEL_CURRENT 48
#define FONTSEL_ORDER 64        /* FONTSEL cell 64+k: the font loaded k-th (k >= 1) */
#define MAX_FONTS 8000
/* The math families: cells 0..47 hold families 0..15 at the three sizes (size 0, 16 or 32 for \textfont, \scriptfont and
 * \scriptscriptfont, plus the family), and in a Unicode document cell FONTSEL_WIDE + 256 * (size / 16) + n holds family n of 16..255
 * (XeTeX's 256 families), beyond the cells of the fonts' order. */
#define FONTSEL_WIDE 8192
_Static_assert(FONTSEL_ORDER + MAX_FONTS < FONTSEL_WIDE, "the order cells end before the wide families");
static inline uint32_t fontsel_family(long fam, long size) {
    if (fam < 16) {
        return (uint32_t)(size + fam);
    }
    return (uint32_t)(FONTSEL_WIDE + 256 * (size / 16) + fam);
}

typedef struct {
    Value *data;
    uint32_t *level;            /* group depth at which the current value was assigned; 0 = global */
    uint32_t *rstamp, *wstamp;  /* serial of the last unit that read / wrote the cell (tracking) */
    uint32_t *kstamp, *sstamp;  /* serial of the last segment that read the kind of its meaning (READ_KIND) / its kind in skipped
                                   text (READ_SKIP) (record.c, note_meaning_kind) */
    size_t size;
    Value deflt;
    bool holds_toks;            /* some values in this region are token-list indices (see cell_tok_index) */
} Region;

/* More hash-consed identity data (roadmap 4.2, 5.7). A blob is the content of a file; two files
 * have the same content id exactly when their bytes are equal (hash to reject, full compare to
 * accept). A virtual-file chain node is a file's content built by appends: node = (parent node,
 * appended chunk), interned the same way, so the id of a virtual file is a value a cell can hold
 * without ever hashing the whole file again. Equal bytes reached by different appends get
 * different nodes, which only costs a re-execution, never a wrong reuse. Neither table is
 * freed during a run. */
typedef struct { uint8_t *data; size_t length; uint64_t hash; } Blob;
typedef struct { Blob *items; size_t count, capacity; uint32_t *slots; size_t slot_capacity; } BlobTable;
typedef struct { uint32_t parent; uint64_t hash; uint8_t *bytes; size_t length; } VChainNode;
typedef struct { VChainNode *items; size_t count, capacity; uint32_t *slots; size_t slot_capacity; } VChainTable;

/* Hash-consed immutable objects (roadmap 4.2). A cell holds an index; index 0 is always the
 * empty token list / the zero glue.
 *
 * Token lists are reference counted by their holders: cells and RESTORE entries of the save
 * stack (and, from M3, execution records). A list whose count drops to zero leaves the table
 * and its index is reused. Input levels keep their own reference to the TokList itself, so a
 * macro may be redefined while it is being read. Glue specifications are 16 bytes each and
 * stay append-only. */
typedef struct { int32_t width, stretch, shrink; uint8_t stretch_order, shrink_order; uint8_t fresh; } GlueSpec;   /* fresh: a zero specification that is not TeX's shared zero_glue (an alignment preamble's \tabskip=0pt, M7) */
typedef struct {
    TokList **lists;            /* NULL for a released index and for a box entry */
    Node **boxes;               /* box entries: interned by structure, same counts as token lists */
    size_t count, capacity;
    uint32_t *slots;            /* open addressing over list hashes; 0 = empty slot */
    size_t slot_capacity;
    size_t tokens;              /* tokens in live lists, for the main-memory limit */
    uint32_t *refs;             /* holders of each index (cells and the live save stack); index 0 is never counted */
    uint32_t *rrefs;            /* holders that are records of the incremental model (record.c): bodies, shadow stack */
    size_t rec_only;            /* tokens in lists that only records hold: not part of the state, so not counted against main memory */
    uint32_t *free_list;        /* released indices, reused by toktab_intern */
    size_t free_count, free_capacity;
} TokTable;
/* Hyphenation data (hyph.c): an append-only identity table whose nodes are (parent, one pattern or one exception). */
typedef struct { uint32_t parent; uint8_t kind, lang; uint32_t length; uint8_t *data; uint64_t hash; } HyphNode;
/* `borrowed`: the nodes below this index came from a format snapshot and their `data` points into a chunk of it inflated
 * (`fmt_chunks`, kept with the table); they are not freed one by one. Such a node is decoded from the snapshot the first time it
 * is asked for (hyph_node): `decoded` has a bit per borrowed node, the tables and the deflated bytes are in the snapshot, which the
 * session keeps for as long as the state lives (fmt.c, w_node_table). Read nodes through hyph_node, never through `items`
 * directly. */
typedef struct {
    HyphNode *items;
    size_t count, cap;
    uint32_t *slots;
    size_t slot_cap;
    size_t borrowed;
    uint8_t *decoded;
    const uint8_t *fmt_chunk_table;
    const uint8_t *fmt_group_table;
    const uint8_t *fmt_area;
    size_t fmt_area_length;
    uint8_t **fmt_chunks;           /* the chunks inflated so far (NULL: not yet) */
    size_t fmt_nchunks;
} HyphTable;
struct HyphLang;
struct LineBreak;
typedef struct {
    GlueSpec *specs;
    size_t count, capacity;
    uint32_t *slots;
    size_t slot_capacity;
} GlueTable;

#define IS_EXPANDABLE(cmd) ((cmd) == 0 || (cmd) >= 200)
enum { LV_FILE, LV_TOKENS };
enum { TT_BACKED_UP, TT_INSERTED, TT_MACRO, TT_PARAMETER_LIST, TT_UNEXPANDED };
enum { TT_U_TEMPLATE = 16, TT_V_TEMPLATE };    /* alignment templates (M7) */
enum { TT_OUTPUT_TEXT = 18 };                  /* the token list of an output routine (M8) */
/* the other kinds TeX tells apart, which only the context lines of an error show */
enum { TT_EVERY_PAR = 19, TT_EVERY_MATH, TT_EVERY_DISPLAY, TT_EVERY_HBOX, TT_EVERY_VBOX, TT_EVERY_JOB, TT_EVERY_CR, TT_MARK, TT_EVERY_EOF, TT_WRITE,
       TT_INTER_CHAR };

/* An argument of a macro call: tokens in the `args` buffer of the call's level (InputLevel), which does not change while the
 * level exists. */
typedef struct { const Token *tokens; size_t length; } MacroArg;

/* One level of the input stack: an open file with its current line, or a token list.
 *
 * Most levels are token lists that live for a few tokens, so a token level is made by setting the fields of its own block and
 * nothing else (mouth.c, push_tokens): the fields of the file block are then whatever an earlier level left there, and may be read
 * only where `kind` is LV_FILE. A file level is cleared whole, which leaves `index` and `count` zero: "index < count" is the one
 * test get_next makes before it takes the next token of a list. `tokens` may point at `one` inside the level, so the stack is
 * allocated once at its full size (INPUT_STACK_MAX levels, by state_new) and never moves. One more level sits below the first
 * (`input[-1]`), cleared and never used for input: `input_top` points at it while the stack is empty, so that the same test
 * sends get_next the long way then too. */
#define INPUT_STACK_MAX 10000

/* Roadmap 5.94: the macro calls a unit makes outside output routines (TexState.unit_calls) after which main_control may take a loop
 * checkpoint though no paragraph ended (rec_loop_checkpoint). Units of the body of a document (a paragraph, a section heading with
 * hyperref and cleveref: about 1,500) stay whole; the long ones are split (LaTeX's \begin{document}, which reads the .aux, the
 * bookmarks, ...). At 1,024 the headings of the structural article were split, and a line added after them cost 40% more; 2,048 to
 * 8,192 gave the same savings, 16,384 half of them (tools/bench/structural.py). */
enum { LOOP_CALLS = 8192 };
typedef struct {
    int kind;
    /* LV_TOKENS */
    int token_type;
    size_t index;               /* the next token to read */
    size_t count;               /* how many tokens the level has */
    const Token *tokens;        /* the tokens: those of `list`, of `param`, or `one` */
    TokList *list;              /* NULL for the one- and two-token levels kept in `one`, and for an argument */
    TokBuf *args;               /* TT_MACRO: the tokens of all its arguments, back to back (a buffer of the pool, freed with the level) */
    NameId macro_name;          /* TT_MACRO: the control sequence, for context lines */
    int param_count;            /* TT_MACRO: how many parameters this call holds on TeX's parameter stack */
    long param_start;           /* TT_MACRO: where they are on it */
    Token one[2];
    /* LV_FILE */
    uint8_t *line;              /* current line, with room for the end-of-line character */
    long loc, limit;            /* next unread index and last valid index into line */
    int state;                  /* N, M or S of the tokenizer */
    const uint8_t *data;        /* whole file, read at open */
    size_t length, position;
    char *name;                 /* a file: the path of its FILE cell when it was read from disk (in the output directory when it was
                                   found there), else the name found (files.c, start_input) */
    int name_code;              /* 1..17 a \read stream; 18, 19 a pseudo file (\scantokens); 20 a file */
    long line_number;
    uint8_t *file_storage;
    bool eof_seen;              /* \everyeof has been inserted for this file */
    size_t *line_lens;          /* pseudo files: the length of each line, in order */
    size_t line_count, next_line;
    size_t outer_file;          /* TexState.input_file as it was before this level was pushed */
    uint32_t serial;            /* which opening of a file this level is (TexState.file_serial): a unit that ends on the level it began on
                                   has left the levels below it alone (record.c, roadmap 5.31) */
    bool on_disk;               /* the file was read from disk through its FILE cell (not the TeX tree, not a file this run wrote): a
                                   checkpoint may be taken inside it (5.31) */
    uint64_t birth;             /* which push of a level this is (TexState.level_births): the recorder tells a level from one pushed
                                   later in its place, and knows whether any level was pushed since (record.c, roadmap 5.51) */
    uint32_t sync_col;          /* LV_TOKENS: the column word (sync.c, 5.91) of the one token put back (back_input), else SYNC_COL_NONE */
    bool interchar_char;        /* LV_TOKENS: the character put back by \\XeTeXinterchartoks (XeTeX's backed_up_char, xetex.c) */
} InputLevel;

enum { SCAN_NORMAL, SCAN_SKIPPING, SCAN_DEFINING, SCAN_MATCHING, SCAN_ALIGNING, SCAN_ABSORBING };

/* Save stack entries (roadmap 5.5). */
enum { SAVE_RESTORE, SAVE_TOKEN, SAVE_BOUNDARY };
/* BOUNDARY: whether its line is one of the file the unit that opened the group began in (the root file, or the file of a checkpoint
 * inside an included file): record.c moves it with its unit (roadmap 5.20, 5.31). A line of another file open when the unit began (an
 * outer file, read after the unit's own file ended) is SAVE_LINE_OTHER: it does not move with the unit (roadmap 5.42). */
enum { SAVE_LINE_OTHER, SAVE_LINE_UNIT };
typedef struct {
    uint8_t kind, group;
    uint32_t level;             /* RESTORE: the level the saved value had; BOUNDARY: SAVE_LINE_UNIT or SAVE_LINE_OTHER */
    Cell cell;                  /* RESTORE */
    Value value;                /* RESTORE: the old value; TOKEN: the token; BOUNDARY: line */
} SaveEntry;

typedef struct { int limit, cur_if; long line; } CondEntry;
enum { IF_CODE = 1, FI_CODE = 2, ELSE_CODE = 3, OR_CODE = 4 };
enum { UNLESS_CODE = 32 };         /* added to the code of a conditional that \unless turned round */

/* A file opened for \read, and the files written by \openout. Output files are virtual: held
 * in memory (identity data, roadmap 5.7) and written to disk when the run ends. */
enum { READ_CLOSED, READ_JUST_OPEN, READ_NORMAL };
/* Stream bindings are STREAM cells: read stream i has its state in cell 2i, its position in
 * 2i+1 and the content id (a blob, 0 = none) of the file it reads in 64+i; write stream j has
 * "open" in 32+2j and its virtual file in 33+2j. The bytes of an opened file are immutable
 * identity data. */
typedef struct { char *name; StrBuf data; } VFile;
/* A virtual file is also an effect of a shell command on the working directory (shell.c): the first byte of its name says which. A name
 * whose first byte is 1 to 5 is a command's: 1 a file it wrote (the data), 2 a file it removed, 3 a directory it made, 4 a directory it
 * removed; 5 marks a name of TeX's own that begins with a byte from 1 to 5. Any other name is TeX's own, as written. */
typedef enum {
    VFILE_TEX,                      /* written by \openout */
    VFILE_CMD_WRITTEN,
    VFILE_CMD_REMOVED,
    VFILE_CMD_DIR_MADE,
    VFILE_CMD_DIR_REMOVED
} VFileKind;
enum { VFILE_ESCAPE = 5 };
static inline VFileKind vfile_kind(const char *name) {
    unsigned char first = (unsigned char)name[0];
    switch (first) {
    case 1:
        return VFILE_CMD_WRITTEN;
    case 2:
        return VFILE_CMD_REMOVED;
    case 3:
        return VFILE_CMD_DIR_MADE;
    case 4:
        return VFILE_CMD_DIR_REMOVED;
    default:
        return VFILE_TEX;
    }
}
/* The path of a virtual file (its name without the mark). */
static inline const char *vfile_path(const char *name) {
    unsigned char first = (unsigned char)name[0];
    if (first >= 1 && first <= VFILE_ESCAPE) {
        return name + 1;
    }
    return name;
}
/* Whether a virtual file holds bytes that a reader finds at its path (TeX's own, or one a command wrote): the other kinds say that there
 * is no file there. */
static inline bool vfile_is_file(const char *name) {
    VFileKind kind = vfile_kind(name);
    switch (kind) {
    case VFILE_TEX:
        return true;
    case VFILE_CMD_WRITTEN:
        return true;
    case VFILE_CMD_REMOVED:
        return false;
    case VFILE_CMD_DIR_MADE:
        return false;
    case VFILE_CMD_DIR_REMOVED:
        return false;
    }
    return false;
}
typedef struct TreeIndex TreeIndex;

/* Audit of the plain fields below against roadmap rule 7. Semantic state is in `regions`
 * (cells), the interned tables, and the save stack and conditional stack. Everything else is:
 *   identity     `names` (append-only), the interned tables, `par_id` and the frozen names
 *   output       `log`, `file_offset`, `term_offset`, `max_print_line`, `error_line`, `error_count`,
 *                `failed`, `exit_status`, the write streams: the transcript. At M3 these are
 *                reproduced from the recorded effects of replayed units, not tracked as cells.
 *   transient    `cur_*`, `scanner_status`, `warning_index`, `tally`, `capture`, scratch: valid
 *                only inside one command, so never live at a checkpoint (5.1).
 *   position     `input*`, `force_eof`, `open_parens`: at a checkpoint the stack is exactly the
 *                root file at a line start, so this is the source offset, not semantic state.
 *   run          `etex_mode`, `jobname`, `ended`: fixed for the life of a run.
 *   stack state  `save`, `group_depth`, `cur_group`, `cond`: the save stack travels with units
 *                as in 5.5; the conditional stack is empty at every checkpoint. */
/* One level of TeX's semantic nest (a list being built). At a checkpoint the nest is the outer vertical list alone (roadmap 5.1), or
 * that list and the empty horizontal list of the outer paragraph after a display or \noindent (5.89), whose fields cross it as the
 * PS_PARA cells; a box under construction lives and dies inside one unit. The outer vertical list is the PSEUDO cells PS_CONTRIB,
 * PS_PREVDEPTH, PS_PREVGRAF and the last glue, penalty and kern. */
typedef struct {
    int mode;                   /* TeX's mode: +-1 vertical, +-2 horizontal, +-3 math; negative = internal/restricted */
    long mode_line;
    NodeVec list;
    long space_factor, clang;   /* horizontal */
    long prev_depth, pg;        /* vertical: for the outer level these are the cells PS_PREVDEPTH and PS_PREVGRAF */
    long box_context, spec_code, spec_dimen;    /* what TeX keeps on the save stack below a box group */
    long saved_num;             /* \insert number (255 for \vadjust), or the stage of a \discretionary */
    long saved_pre;             /* \vadjust pre: pdfTeX's second saved word */
    int group;                  /* the group this level was pushed for, for consistency checks */
    /* math (M6); a math list is a level of mode +-3 whose `list` holds nodes and noads */
    Node *incompleat;           /* TeX's incompleat_noad: the generalized fraction whose numerator is done (owned) */
    Node *delim_ptr;            /* e-TeX's delim_ptr: the \left or \middle noad of the list (borrowed; in `list` or in a numerator) */
    Node *target;               /* what TeX keeps as saved(0) under a math group: the noad whose field the group fills (borrowed) */
    int target_field;           /* 0 nucleus, 1 supscr, 2 subscr */
    size_t *traps; size_t ntraps, ctraps;   /* vertical: indices in `list` of boxes that swallow what is appended after them (build.c, nest_settle_traps) */
    uint32_t mode_serial;       /* the serial of the file mode_line is a line of (InputLevel.serial; 0: none), roadmap 5.89 */
    int lang0, l_hyf, r_hyf;    /* horizontal: the language, \lefthyphenmin and \righthyphenmin at the start of the paragraph; \lefthyphenmin and \righthyphenmin as they were when the paragraph began (TeX keeps them in prev_graf) */
    /* horizontal: where the material of each source line begins in `list`, as NodeSync pairs (index, line id; sync.c, roadmap 5.90).
     * Output only: nothing TeX does reads it; it becomes the NodeSync of the boxes made from the list. */
    uint32_t *sync;
    uint32_t nsync, csync;
    /* horizontal: the column word (sync.c, 5.91) of each character or ligature node of `list` that has one, as pairs (index, column
     * word) with increasing indices; output only, like `sync`, and made into the column entries of the boxes made from the list */
    uint32_t *cols;
    uint32_t ncols, ccols;
} NestFrame;

typedef struct SharedLeaf { uint8_t type, subtype; int32_t width, a; long b; Node *node; } SharedLeaf;
struct Font;

/* Where the value that the last scan of a number or dimension produced came from, while the operands of a comparison are scanned
 * (record.c, rec_cmp_begin; roadmap 5.38): from nothing the recorder can work out again, from a cell read as it is, or from the digits
 * of a parameterless macro, read straight through. */
typedef enum { CMP_SRC_NONE, CMP_SRC_CELL, CMP_SRC_DIGITS } CmpSrcKind;
typedef struct {
    CmpSrcKind kind;
    Cell cell;                  /* the cell (CMP_SRC_CELL) or the macro's meaning (CMP_SRC_DIGITS) */
    uint32_t read_pos;          /* where the piece's read of it is in the recorder's list of reads */
    int cmd;                    /* CMP_SRC_DIGITS: the macro's command (\long, \outer or neither) */
} CmpSrc;

/* The state of that scan. Transient: it lives from the first operand of a conditional to its outcome. */
typedef struct {
    bool on;                    /* the operands of a comparison are being scanned */
    bool spoiled;               /* a conditional began among them: the comparison is recorded as reads of values */
    CmpSrc src;                 /* the source of the last value scanned */
    Cell meaning_cell;          /* the macro whose meaning get_next read last, where that read is if it was the piece's first (else */
    uint32_t meaning_pos;       /* CMP_NO_READ), and the place on the input stack just after its token (rec_cmp_fresh) */
    size_t meaning_depth, meaning_index;
    long meaning_loc, meaning_line;
    /* the last parameterless macro of digits called: its level on the input stack, its digits, how many of them have been read as
     * the digits of a number, in order */
    bool macro_on;
    uint32_t macro_serial;      /* counts such calls, so that a number knows its digits all came from one */
    Cell macro_cell;
    uint32_t macro_pos;
    int macro_cmd;
    const struct TokList *macro_list;
    size_t macro_depth;         /* input_length with the macro's level on top */
    size_t macro_first;         /* the index of its first digit in the list */
    uint32_t macro_digits, macro_next;
    /* a digit of that macro that back_input put back: the level it is on, and which digit it is */
    bool backup_on;
    size_t backup_depth;
    uint32_t backup_digit;
} CmpScan;
enum { CMP_NO_READ = UINT32_MAX };

/* A parameterless macro M whose body one macro call C reads to its end while it matches its parameters (rec_proj.c, roadmap 5.51):
 * `\expandafter C M`, or `\expandafter C\expandafter t M` with tokens put back between. PROJ_CANDIDATE: \expandafter has expanded M, and C has not been called yet; PROJ_MATCHING:
 * C is matching its parameters, and every token it reads is logged. Transient: it lives from that \expandafter to the end of C's
 * matching, and the watch from there to the \ifx that reads one of C's arguments (rule B). */
enum { PROJ_IDLE, PROJ_CANDIDATE, PROJ_MATCHING };
enum { PROJ_PARAMS = 9, PROJ_PRE_MAX = 8, PROJ_LOG_MAX = 65536 };
typedef struct {
    int state;
    uint32_t serial;            /* the segment (rec_serial) it began in */
    int errors, history;        /* error_count and history then */
    Cell cell;                  /* M's meaning, and where its read is in the piece's record of reads */
    uint32_t pos;
    int cmd;                    /* M's command */
    const struct TokList *list; /* M's body, the level it is on, and where the body begins in the list */
    uint32_t first;
    uint64_t body_birth;
    size_t body_depth;          /* input_length with M's level on top */
    /* PROJ_MATCHING: the tokens \expandafter put back between C's token and M's body (read first by the matching), C's parameter text
     * (from after a \protected mark), whether C is \long, and the tokens read so far */
    Token pre[PROJ_PRE_MAX];
    uint32_t npre;
    const struct TokList *c_list;
    uint32_t c_r0;
    bool c_long;
    bool logging;
    Token *log;
    size_t nlog, logcap;
    /* rule B: the record just made, whose arguments of one token used once by C's body an \ifx may read alone */
    bool watch;
    uint32_t watch_serial;
    int watch_errors, watch_history;
    size_t watch_rec;
    uint64_t watch_birth;       /* C's level */
    size_t watch_depth;
    uint32_t watch_mask;        /* bit k: argument k + 1 */
    const Token *watch_arg[PROJ_PARAMS];
} ProjScan;

typedef struct ShellMemo ShellMemo;    /* the runs of shell commands of this state (shell.c) */

typedef struct TexState {
    Region regions[REGION_COUNT_];
    Names names;
    TokTable toktab;
    GlueTable gluetab;

    /* printing */
    int file_offset, term_offset, max_print_line, error_line;
    long tally;
    StrBuf *capture;            /* non-NULL while printing into a string (TeX's new_string) */
    bool live_page_piece;       /* record.c runs the page piece of a replayed unit on its own: the input stack is not the unit's */
    bool live_page_context;     /* ... and it asked for the context of the input, which it cannot show */
    bool page_defer;            /* record.c runs several page pieces of a replayed unit as one run (5.66): the page builder keeps the
                                   page it built in its copy (PageBuilder.dirty) instead of storing it in the page cell after every
                                   call; page_defer_end stores it */
    char *terminal_line;        /* what TeX's terminal level holds: the name of the root file as it was given (context lines "<*> ...") */
    bool terminal_read;
    long terminal_endline;      /* \\endlinechar when the job started: the character TeX appended to the terminal line (none if outside 0..255) */
    bool terminal_endline_known;
    int half_error_line;
    bool pseudo;                /* ... or into the buffer of a context line (TeX's pseudo selector: unprintable characters as ^^ notation) */
    bool log_only;              /* TeX's selector is log_only: inside a diagnostic with \tracingonline <= 0, or left so by the old_setting quirk (print.c) */
    bool old_setting;           /* TeX's global old_setting, which begin_diagnostic sets and end_diagnostic restores */
    bool term_only;             /* printing the end-of-job note on the terminal alone */
    int history;                /* HISTORY_SPOTLESS ... HISTORY_FATAL (tex.h) */
    int hist_floor;             /* highest history the running unit asked for (record.c) */
    int selector_extra;         /* write stream being printed to, or -1 */
    StrBuf *write_target;
    StrBuf logbuf;              /* the transcript, in memory; the effects stream of record.c (written out at commit) */
    bool unit_uses_line, unit_reads_save_line, unit_reads_history;   /* what the running unit looked at (record.c) */
    bool unit_errors;           /* the running unit raised an error (record.c taints it; error_count alone is not enough: end_graf resets it) */
    bool unit_resets_errors;    /* the running unit executed end_graf's error_count:=0, which a replay must repeat */
    bool unit_fired;            /* the running unit's page builder fired (page.c, fire_up): a page piece that ships a page or runs the
                                   output routine, which a reflow does not run again with others when it may be reused alone (F_FIRED) */

    /* errors */
    int error_count;
    bool failed;
    jmp_buf jump;               /* fatal errors and unsupported features unwind to here */
    int exit_status;
    bool deletions_allowed;

    /* mouth */
    InputLevel *input;          /* INPUT_STACK_MAX levels, with one unused level below them (see InputLevel) */
    InputLevel *input_top;      /* &input[input_length - 1]: the level being read (mouth.c keeps it) */
    size_t input_length;
    size_t input_file;          /* the innermost file level, as its index plus one; 0 when no file is open */
    /* cursor sync columns (sync.c, roadmap 5.91): where in its line (an index of InputLevel.line) the last token read from a file
     * began, and where the last control sequence read from the line of the innermost file being read began (SYNC_COL_NONE: none
     * since that line was read). Output only; transient within a line (record.c) */
    uint32_t sync_file_at, sync_cs_at;
    uint32_t file_serial;       /* the serial of the last file level pushed (InputLevel.serial; wraps after 2^32 openings) */
    size_t unit_files;          /* the file levels input[0 .. unit_files-1] were open when the running unit began and have not been closed
                                   since (record.c sets it at each checkpoint, mouth.c lowers it when one of them ends): the numbers of
                                   their lines depend on text the unit did not read (current_line_is_old, roadmap 5.31) */
    uint32_t unit_anchor_serial;  /* the serial of the file level the running unit began in (record.c sets it at each checkpoint; 0, no
                                   file, without a recorder): a group opened in that file holds a line that moves with the unit, and
                                   only there (new_save_level, roadmap 5.42) */
    bool force_eof;
    int open_parens;
    int cur_cmd;
    long cur_chr;
    NameId cur_cs;
    Token cur_tok;
    int scanner_status;
    long align_state;
    NameId warning_index;
    const TokBuf *runaway_buffer;
    size_t runaway_start;       /* while scanner_status is SCAN_MATCHING: where the argument being scanned starts in runaway_buffer */
    NameId par_id, write_loc;
    NameId frozen_relax, frozen_endgroup, frozen_fi, frozen_cr, frozen_endcsname, frozen_protection, frozen_nullfont, frozen_end_write, frozen_primitive;
    NameId frozen_right;        /* math (M6): the frozen \right that off_save inserts */
    NameId frozen_endv, frozen_end_template;   /* TeX's frozen_endv and frozen_end_template (M7) */
    NameId frozen_last;         /* hidden names frozen_protection+1 .. frozen_last cannot be redefined */
    bool name_in_progress;      /* a file name is being scanned */
    long skip_line;

    /* scanning */
    long cur_val;
    int cur_val_level;
    int radix;
    int cur_order;

    /* conditionals */
    CondEntry *cond;
    size_t cond_length, cond_capacity;
    int if_limit, cur_if;
    long if_line;
    /* box records (rec_box.c, roadmap 5.41): while a box is being recorded, the depth of the input stack at which a pop takes a level that
     * was there when the box began (0: none is watched), and the lowest depth of the conditional stack since the innermost box began */
    size_t box_watch;
    size_t box_cond_low;
    /* (record.c, roadmap 5.49) the depth of the conditional stack when the running unit began, and whether the unit looked at a
     * conditional that was open then (a \fi, \else or \or at or below that depth, \showifs, \currentiflevel, ...): such a unit is
     * replayed only on the same conditional stack, and leaves the one it left */
    size_t unit_cond_base;
    size_t unit_cond_low;           /* the lowest depth since the running unit began: the conditionals above it at its end are its own */
    bool unit_cond_read;
    unsigned long cond_read_count;  /* how many times the depth, type or branch of a conditional was looked at (rec_note_cond_read): a
                                       box with such a look inside keeps no record, since it would not see what it saw before */
    /* (pdfext.c, roadmap 5.43) the node of the last \pdfstartlink, which has no object number until \pdflastlink asks for one; only
     * compared with the nodes of the lists being built, never followed. Transient inside one unit: cleared when a unit begins, when a box
     * record that made a link is applied (that link was not made by this run) and with the rest at the start of a build */
    Node *link_unnumbered;
    /* (pdfext.c, roadmap 5.46) the same for the last \pdfannot made inside a list being built, until \pdflastannot asks for its number;
     * cleared in the same places (a box record applied clears it when it wrote PS_LASTANNOT) */
    Node *annot_unnumbered;
    /* (pdfext.c, "object numbers") what pdf_objects_add has added to PS_OBJPTR and PS_OBJSTM_OBJS in this process, counts that only
     * grow: the number pdfTeX gave the link or annotation above is the counter now less what was added since it was scanned (the
     * marks), which pdf_last_link works out without a record of its own. A box record applied adds what its pieces added. */
    long objects_added, streamed_added;
    long link_mark_objects, link_mark_streamed;
    long annot_mark_objects, annot_mark_streamed;

    /* grouping */
    SaveEntry *save;
    size_t save_length, save_capacity;
    int group_depth;            /* cur_level - level_one */
    int cur_group;
    TokBuf after_assignment;    /* at most one token; TeX's after_token */
    bool have_after_token;
    Token after_token;

    /* files */
    BlobTable blobs;
    VChainTable vchains;
    char **fpaths;              /* disk files consulted, by id: a FILE cell holds the content id (2id) and the mtime (2id+1) */
    uint8_t *fpath_kinds;       /* what each path's FILE cells hold (FpathKind; ident.c), by id */
    size_t fpath_count, fpath_capacity, fpath_kinds_capacity;
    char *jobname;
    char *output_dir;
    TreeIndex *tree;            /* the TeX tree index, built on the first lookup that needs it */
    TreeIndex *tfm_tree;        /* the same for fonts/tfm */
    TreeIndex *mf_trees[2];     /* the same for metafont and fonts/source (mfont.c) */
    TreeIndex *ot_trees[3];     /* the same for fonts/opentype, fonts/truetype and fonts/misc (otfont.c) */
    VFile *vfiles;
    size_t vfile_count;

    /* scratch owned by the state so that a fatal error cannot leak it */
    TokBuf message_tokens;
    StrBuf message_text;
    TokBuf def_tokens;

    /* run */
    bool ended;
    bool etex_mode;
    bool unicode;               /* a Unicode document (docs/tex-core-roadmap.md 5.92, dockind.c): 21-bit characters, UTF-8 input, the
                                   XeTeX primitives instead of pdfTeX's own; otherwise characters are bytes, as in pdfTeX. Fixed for the run */
    bool kind_from_files;       /* an 8-bit document whose build is abandoned when it opens a package file that needs a Unicode engine
                                   (files.c, start_input; dockind.h): a LaTeX run whose format was not given. Fixed for the run */
    bool wants_unicode;         /* the build was abandoned for that reason (rec_build.c reads it); cleared when a build starts */
    int mode;                   /* VMODE_ID, or 0 while expanding for \write */
    bool arith_error;
    bool glue_fresh;            /* scan_glue built a new spec (rather than returning an existing one) */
    bool internal_glue_fresh;   /* the glue scan_something_internal returned is a new spec: an expression that computed one, or
                                   \mutoglue, \gluetomu or \lastskip of one (the rest are registers and parameters, which share theirs) */
    int long_state;             /* macro_call: CMD_CALL, CMD_LONG_CALL, or CMD_OUTER_CALL after an \outer error */
    bool is_in_csname;
    long param_ptr;             /* TeX's parameter stack: the arguments of the macro calls on the input stack */
    MacroArg *param_stack;
    size_t param_capacity;
    int expand_depth;
    long remainder;
    TokBuf **pool_tok;          /* buffers handed out by tb_new; owned by the state */
    size_t pool_tok_len;
    TokBuf **free_tok;          /* returned buffers, reused */
    size_t free_tok_len, free_tok_cap;
    StrBuf **pool_str;          /* buffers handed out by sb_new; owned by the state */
    size_t pool_str_len, pool_str_cap;
    StrBuf **free_str;          /* returned buffers, reused (room for pool_str_cap) */
    size_t free_str_len;
    /* typesetting (M4) */
    NestFrame *nest;            /* nest[nest_len-1] is the current list; nest[0] is outer vertical mode */
    size_t nest_len, nest_cap;
    struct Font **fonts;        /* identity data: loaded TFM files, by id; 0 is \nullfont */
    size_t nfonts, fonts_cap;
    struct { NameId id; long font; } *fcs;   /* identity data: the hidden names that stand for fonts (font_id_base+f) */
    size_t nfcs;
    char **fid_text;            /* identity data: font identifier texts (the name \font was given) */
    size_t nfid, fid_cap;
    StrBuf glyph_map;           /* the \\pdfglyphtounicode entries of the format as name NUL value NUL, in order (read from the format; a run's own entries are items of the output) */
    HyphTable hyph;             /* identity data: pattern and exception chains (hyph.c) */
    HyphTable ident;            /* identity data: colour stacks and link chains (hyph.c, ident_intern), apart from the patterns so
                                 * that looking these up does not hash the 441,000 pattern nodes of a format */
    struct HyphLang *hyph_lang[256];   /* derived data: the lookup structures, one per language */
    struct LineBreak *lb;       /* scratch of the line breaker, freed by nest_reset and state_free */
    NodeRegistry nodes;         /* every live node and list (node.c); swept by state_free */
    /* The shared leaf nodes (build.c, shared_leaf; 5.78): one glue, kern or penalty node for each value appended where nothing
     * changes it afterwards (spaces between words, kerns between letters, glue and penalties between lines), held by the table and
     * shared by every list that has it (as char_node shares a character's). Open addressing, at most half full; never emptied
     * before state_free, so that lists made in any build of the process hold the same node for the same leaf. */
    struct SharedLeaf *leaves;
    size_t leaves_cap, leaves_count;
    Node *cur_box;              /* TeX's cur_box: the box just built or fetched */
    Node *just_box;             /* TeX's just_box: the last line of the paragraph just broken for a display (math.c; owned, NULL otherwise) */
    long hp_shrink[4];          /* the totals of shrinkability of the last hpack (TeX's total_shrink, read by after_math) */
    bool set_box_allowed;
    struct AlignRec *al;        /* the alignment in progress (M7, align.c): transient, freed by nest_reset; NULL at every checkpoint */
    long pack_stretch[4], pack_shrink[4];   /* hpack/vpackage leave their glue totals here (fin_col reads them) */
    bool pack_no_rule;          /* fin_align packs the preamble with \overfullrule taken as 0 */
    bool pack_expand;           /* the next hpack packs a line of a paragraph: it applies font expansion (pdfexp.c) */
    uint32_t *pack_merges;      /* the native words the last hpack merged (pack.c): pairs (the merged word's index in the box, how many
                                   items of the list after it went into it), read by sync_tags_merged straight after (never across a
                                   command) */
    uint32_t pack_nmerges, pack_cmerges;
    long pack_begin_line;       /* hpack's report says where a paragraph or alignment began; 0 otherwise */
    long font_in_short_display;
    bool online_override;       /* char_warning with \tracinglostchars > 1 acts as if \tracingonline were 1 */
    struct Rec *rec;            /* recorder, timeline and session (record.c); NULL when not recording */
    uint32_t rec_serial;        /* serial of the unit being executed; stamps compare against it */
    NodeVec oscript;            /* M9: nodes appended to the outer vertical list by the running unit, not yet handed to the page builder (build.c, record.c) */
    int poll_count;             /* M9: tokens until the next look at the clock and at stdin (record.c rec_poll) */
    int g_pb_depth;             /* M9: nesting of page_build calls (page.c) */
    bool mc_nested;             /* M9: main_control runs an output routine on behalf of a replayed unit and stops when it has ended */
    bool census;
    long start_time;            /* the moment the run is taken to have started (init_date_and_time): \\pdfcreationdate, roadmap 4.6 */
    bool start_utc;             /* it came from SOURCE_DATE_EPOCH: dates are written in UTC */
    bool draft;                 /* --draft: an undefined control sequence met by main_control is drawn in red (draft.c); fixed for the run */
    bool shell_escape;          /* --shell-escape: \write18 runs its command (shell.c); fixed for the run, part of a session's identity */
    ShellMemo *shell_memo;      /* the commands this state ran, what they read and did (shell.c); not saved */
    bool draft_fetch;           /* the caller of get_x_token or x_token takes an undefined control sequence as a draft mark (mouth.c); transient */
    bool name_fetch;            /* get_r_token is fetching the name a command defines: its meaning is not an input (mouth.c); transient */
    bool append_fetch;          /* scan_toks, not expanding, is fetching a token it only appends: its meaning is read for its kind
                                   (cmd_kind_plain, mouth.c); transient */
    NameId draft_name;          /* the control sequence of the draft mark that main_control is about to draw; transient between expand and main_control */
    bool para_ignoring;         /* \ignorespaces in the outer paragraph's empty list left the spaces to main_control, which drops them
                                   until another token comes (roadmap 5.89); crosses a checkpoint as PS_PARA */
    uint32_t loop_pars;         /* paragraphs of the outer vertical list ended since the last checkpoint (end_graf): main_control may
                                   take a loop checkpoint after them (roadmap 5.93); counted and cleared only while a build records */
    bool loop_par_tokens;       /* the paragraph being built in the outer vertical list was begun by a token list's tokens, not a file's
                                   text (new_graf): only those count in loop_pars; cleared with it at every checkpoint (5.93) */
    uint32_t unit_calls;        /* macro calls (macro_call) since the running unit began, outside output routines, saturating:
                                   main_control may take a loop checkpoint once there are LOOP_CALLS of them (roadmap 5.94); cleared at
                                   every unit_begin; transient between checkpoints */
    uint32_t unit_calls_output; /* unit_calls when the output routine began: put back when it ends (page.c), so that the page builder's
                                   work, which the unit's page pieces split already (5.18), is not counted; transient inside one */
    bool boundary_ok;           /* main_control is asking get_x_token for its next command: a checkpoint may be taken inside the expansion (mouth.c) */
    bool c_style_fatal;         /* the fatal error came from pdfTeX's C code (pdftex_fail): the closing line has no "!" */
    bool man_on;                /* format build: remember every file read or looked for in vain (the cache key, core.c) */
    bool tree_only;             /* format build: files come from the TeX tree alone, never from the working directory */
    struct ManEnt { char *name; uint64_t hash; uint64_t size; int64_t mtime; bool missing; } *man;
    size_t nman, man_cap;
    char *fmt_path, *fmt_build_id;            /* \\dump writes the snapshot here */
    bool from_format;           /* the run loaded a format (not pdfTeX's iniversion: it closes a PDF file whose images are all written) */
    bool check_refs;            /* NUTEX_CHECK_REFS: recount token-list holders before every command */
    /* pages (M8), in a block of their own */
    struct PageBuilder *pb;     /* build_page's working copy of the lists while it runs (page.c); freed by nest_reset */
    long best_height_plus_depth;/* vert_break's second result: scratch, valid until the caller has read it */
    bool vpack_quiet;           /* fire_up packs box 255 with \vbadness and \vfuzz taken as 10000 and max_dimen */
    TreeIndex *map_tree;        /* pdfext.c: the font map files, found in the tree (derived data) */
    struct VfCache *vf_cache;   /* vf.c: the virtual fonts read so far (derived data) */
    struct PdfState *pdf;       /* pdfout.c: the shipped pages and document text so far (output, reproduced from recorded effects) and font caches */
    long node_check_floor;      /* node_memory_exhausted looks again only when more nodes than this are live */
    uint32_t node_epoch;        /* its mark for the walk over reachable nodes */
    struct PdfItem *ship_item;  /* page.c: the item being made by ship_out (freed by nest_reset if a fatal error unwinds) */
    /* page.c: the forms being shipped inside a page or form (ship_xform), innermost last: the item each was shipped from and the
     * colour stacks it saved (freed by nest_reset if a fatal error unwinds) */
    struct ShipFrame { struct PdfItem *outer; uint32_t *saved; } *ship_frames;
    size_t nship_frames, ship_frames_cap;
    int32_t *ship_saved;        /* page.c: scratch for the \pdfsave of the page being shipped: h, v and the matrix level, per save */
    size_t ship_saved_cap;
    double *ship_matrix;        /* page.c: scratch for the \pdfsetmatrix stack of the page being shipped, six numbers per matrix */
    size_t ship_matrix_cap;     /* (in matrices) */
    CmpScan cmp;                /* the operands of a comparison being scanned (record.c, rec_cmp_begin); transient */
    ProjScan proj;              /* a macro body read whole by one call's matching (rec_proj.c, roadmap 5.51); transient */
    uint64_t level_births;      /* levels pushed on the input stack so far (InputLevel.birth); only rises */
    /* A line given back to its file at a boundary (mouth_read_ahead_back, 5.57): the next token read from that file (born
     * ahead_back_birth), the token that was read ahead (ahead_back_tok: a control sequence, or a character, 5.74), is followed by the
     * used-up list of it that pdfTeX still has on its stack while the command runs ("<recently read>" in a context). Set again where
     * a replayed unit gave the line back (Unit.gives_back, Unit.ahead_tok) and where a build begins after one; cleared by the read
     * and by a replay. The read checks that it read that token again. */
    bool ahead_back;
    uint64_t ahead_back_birth;
    Token ahead_back_tok;
    /* \input opened a disk file and its lookup read the content cell for the file's length alone: the segment that takes the next
     * token reads the cell's value (record.c, rec_file_opened, 5.60); cleared there and where a unit begins or ends. */
    bool file_length_pending;
    Cell file_length_cell;
} TexState;

void toktab_retain(TexState *state, uint32_t index);
void toktab_release(TexState *state, uint32_t index);
/* The same for the records of the incremental model. A list only they hold stays alive but does not
 * count against main memory, so that a warm build hits TeX's capacity limits exactly when a cold one does. */
void toktab_rec_retain(TexState *state, uint32_t index);
void toktab_rec_release(TexState *state, uint32_t index);
/* After interning and storing: frees the list if nothing ended up holding it. */
void toktab_drop_unheld(TexState *state, uint32_t index);
/* Debug aid: recounts every holder and aborts if a count is wrong or a live list is unheld. */
void toktab_check(TexState *state);

/* The token-list index a cell value refers to, or 0. Macros keep theirs in the operand of a
 * call command; token parameters, token registers and the shape arrays hold it directly. */
static inline uint32_t cell_tok_index(Cell cell, Value value) {
    switch (CELL_REGION(cell)) {
    case REGION_MEANING: return MEANING_CMD(value) >= CMD_CALL ? (uint32_t)MEANING_OPERAND(value) : 0;
    case REGION_TOKS: case REGION_TOKSREG: case REGION_BOX: case REGION_INTERCHAR: return (uint32_t)value;
    case REGION_PSEUDO: {
        uint32_t which = CELL_INDEX(cell);
        if (which >= PS_CSTACK_BASE) return 0;                   /* M11 cells hold plain numbers */
        if (which >= PS_MARK_BASE) return value ? (uint32_t)value - 1 : 0;
        return ps_holds_table_entry(which) ? (uint32_t)value : 0;
    }
    default: return 0;
    }
}

/* What the table entry a cell refers to (cell_tok_index) must be: a token list, a list of values or a box (session.c checks a
 * loaded session against it). */
typedef enum { ENTRY_NONE, ENTRY_TOKENS, ENTRY_VALUES, ENTRY_BOX } EntryKind;
static inline EntryKind cell_entry_kind(Cell cell) {
    switch (CELL_REGION(cell)) {
    case REGION_MEANING:
    case REGION_TOKS:
    case REGION_TOKSREG:
    case REGION_INTERCHAR:
        return ENTRY_TOKENS;
    case REGION_BOX:
        return ENTRY_BOX;
    case REGION_PSEUDO: {
        uint32_t which = CELL_INDEX(cell);
        if (which >= PS_CSTACK_BASE) {
            return ENTRY_NONE;
        }
        if (which >= PS_MARK_BASE) {
            return ENTRY_TOKENS;
        }
        if (!ps_holds_table_entry(which)) {
            return ENTRY_NONE;
        }
        if (ps_holds_value_list(which)) {
            return ENTRY_VALUES;
        }
        return ENTRY_BOX;
    }
    case REGION_INT:
    case REGION_DIMEN:
    case REGION_GLUE:
    case REGION_MUGLUE:
    case REGION_COUNT:
    case REGION_DIMENREG:
    case REGION_SKIP:
    case REGION_MUSKIP:
    case REGION_CATCODE:
    case REGION_LCCODE:
    case REGION_UCCODE:
    case REGION_SFCODE:
    case REGION_MATHCODE:
    case REGION_DELCODE:
    case REGION_FONTSEL:
    case REGION_FONTPAR:
    case REGION_HYPH:
    case REGION_STREAM:
    case REGION_FILE:
    case REGION_FONTBIG:
    case REGION_VFILE:
    case REGION_FONTCODE:
    case REGION_FONTEF:
    case REGION_FONTEXP:
    case REGION_LINE:
    case REGION_CHARCLASS:
    case REGION_CPCODE:
    case REGION_COUNT_:
        return ENTRY_NONE;
    }
    return ENTRY_NONE;
}

TexState *state_new(bool etex_mode, bool unicode);
void cell_assign(TexState *state, Cell cell, Value value, bool global);   /* exec.c: assignment with tracing */
void state_free(TexState *state);
void region_grow(Region *region, size_t needed);
/* A zeroed array of `count` elements of `element_size` bytes (freed with free) whose whole pages take no memory until they are touched,
 * wherever malloc finds the block (state.c, roadmap 5.88). */
void *zeroed_lazy(size_t count, size_t element_size);
/* The arrays of a region, for region_give_back (5.86). */
enum { REGION_ARRAY_DATA, REGION_ARRAY_LEVEL, REGION_ARRAY_RSTAMP, REGION_ARRAY_WSTAMP, REGION_ARRAY_KSTAMP, REGION_ARRAY_SSTAMP,
       REGION_ARRAY_COUNT };
size_t region_give_back(Region *region, int array, size_t at, size_t max_pages);
/* Sets a cell outside any log: initial values and the FILE cells that describe the world. */
void cell_init_raw(TexState *state, Cell cell, Value value);
/* Reads a cell without noting a read (the recorder's own use). */
Value cell_peek(const TexState *state, Cell cell);
void save_push_restore(TexState *state, Cell cell, Value old_value, uint32_t old_level);

/* Slow paths of tracking, in record.c. */
void rec_read_first(TexState *state, Cell cell);
void rec_read_beyond(TexState *state, Cell cell);
void rec_write_first(TexState *state, Cell cell, bool level_read);
void rec_note_level_read(TexState *state, Cell cell);
void rec_note_value_read(TexState *state, Cell cell);

/* Called before a cell's value or level changes: logs the old value the first time in a unit. */
static inline void cell_note_write(TexState *state, Cell cell, bool level_read) {
#ifndef NUTEX_NO_TRACKING
    const Region *region = &state->regions[CELL_REGION(cell)];
    if (region->wstamp[CELL_INDEX(cell)] != state->rec_serial) rec_write_first(state, cell, level_read);
#else
    (void)state; (void)cell; (void)level_read;
#endif
}

static inline Value cell_get(TexState *state, Cell cell) {
    const Region *region = &state->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index < region->size) {
#ifndef NUTEX_NO_TRACKING
        if (region->rstamp[index] != state->rec_serial) rec_read_first(state, cell);
#endif
        return region->data[index];
    }
#ifndef NUTEX_NO_TRACKING
    rec_read_beyond(state, cell);
#endif
    return region->deflt;
}

/* The value of a cell when reading it needs nothing but the load: the cell exists and its read has been noted in this piece
 * already. False otherwise, with nothing done: the caller then goes the ordinary way through cell_get. For get_next, which
 * reads the meaning of every control sequence it passes and must not pay for a call that is hardly ever made. */
static inline bool cell_get_noted(const TexState *state, Cell cell, Value *value) {
    const Region *region = &state->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index >= region->size) {
        return false;
    }
#ifndef NUTEX_NO_TRACKING
    if (region->rstamp[index] != state->rec_serial) {
        return false;
    }
#endif
    *value = region->data[index];
    return true;
}

/* The only way to change a cell. A local assignment inside a group saves the old value on the
 * save stack the first time the cell is touched at that depth (TeX's eq_save); a global one
 * marks the cell level 0 so that no enclosing group restores it. A cell is its value and its
 * group level, so the first write in a unit logs both (record.c), and a local write inside a
 * group counts as a read of the level. */
static inline void cell_set(TexState *state, Cell cell, Value value, bool global) {
    Region *region = &state->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index >= region->size) region_grow(region, index + 1);
#ifndef NUTEX_NO_TRACKING
    bool first_write = region->wstamp[index] != state->rec_serial;
#endif
    cell_note_write(state, cell, !global && state->group_depth > 0);
    bool saved = false;
    if (global) region->level[index] = 0;
    else if (state->group_depth > 0 && region->level[index] != (uint32_t)state->group_depth) {
        save_push_restore(state, cell, region->data[index], region->level[index]);
#ifndef NUTEX_NO_TRACKING
        /* the old value now sits on the save stack, and comes back at the end of the group: if this
         * is the first write in the unit, the unit's result depends on that value */
        if (first_write) rec_note_value_read(state, cell);
#endif
        region->level[index] = (uint32_t)state->group_depth;
        saved = true;
    }
    if (region->holds_toks) {
        /* The new value gains a holder first, in case old and new are the same list. The old
         * value loses one unless the save stack has just taken it over. */
        uint32_t incoming = cell_tok_index(cell, value), outgoing = cell_tok_index(cell, region->data[index]);
        if (incoming) toktab_retain(state, incoming);
        if (outgoing && !saved) toktab_release(state, outgoing);
    }
    region->data[index] = value;
}

/* Changes a cell's value but not its group level and saves nothing (TeX's change_box, and the
 * in-place edits of \\wd, \\ht, \\dp): the write is logged like any other. */
static inline void cell_set_keep_level(TexState *state, Cell cell, Value value) {
    Region *region = &state->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index >= region->size) region_grow(region, index + 1);
#ifndef NUTEX_NO_TRACKING
    /* the level passes through unchanged, so the unit's result depends on it: a later local assignment in
     * the same unit saves it, and a replay sets it from the record (the fuzzer found this) */
    rec_note_level_read(state, cell);
#endif
    cell_note_write(state, cell, false);
    if (region->holds_toks) {
        uint32_t incoming = cell_tok_index(cell, value), outgoing = cell_tok_index(cell, region->data[index]);
        if (incoming) toktab_retain(state, incoming);
        if (outgoing) toktab_release(state, outgoing);
    }
    region->data[index] = value;
}

static inline size_t level_length(const InputLevel *l) { return l->count; }
static inline const Token *level_tokens(const InputLevel *l) { return l->tokens; }

/* Interned objects. */
uint32_t toktab_intern(TexState *state, TokList *owned);        /* takes the reference; the index has no holder yet */
TokList *toktab_get(TexState *state, uint32_t index);
uint32_t gluetab_intern(TexState *state, GlueSpec spec);
GlueSpec gluetab_get(TexState *state, uint32_t index);

#endif
