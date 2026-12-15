/* The primitive table: names, command codes, and TeX's print_cmd_chr and print_meaning. */
#include "tex.h"

#include <string.h>

typedef struct { const char *name; int cmd; long chr; int set; } PrimDef;

enum { SET_TEX = 0, SET_ETEX = 1, SET_PDF = 2, SET_XETEX = 3 };

#define T(name, cmd, chr) { name, cmd, chr, SET_TEX }
#define E(name, cmd, chr) { name, cmd, chr, SET_ETEX }
#define P(name, cmd, chr) { name, cmd, chr, SET_PDF }
#define X(name, cmd, chr) { name, cmd, chr, SET_XETEX }

static const PrimDef prims[] = {
    T("relax", CMD_RELAX, 256), T("par", CMD_PAR_END, 256), T("end", CMD_STOP, 0), T("dump", CMD_STOP, 1),
    T("catcode", CMD_DEF_CODE, REGION_CATCODE), T("lccode", CMD_DEF_CODE, REGION_LCCODE),
    T("uccode", CMD_DEF_CODE, REGION_UCCODE), T("sfcode", CMD_DEF_CODE, REGION_SFCODE),
    T("mathcode", CMD_DEF_CODE, REGION_MATHCODE), T("delcode", CMD_DEF_CODE, REGION_DELCODE),
    T("textfont", CMD_DEF_FAMILY, 0), T("scriptfont", CMD_DEF_FAMILY, 16),
    T("scriptscriptfont", CMD_DEF_FAMILY, 32),
    T("count", CMD_REGISTER, INT_VAL), T("dimen", CMD_REGISTER, DIMEN_VAL),
    T("skip", CMD_REGISTER, GLUE_VAL), T("muskip", CMD_REGISTER, MU_VAL),
    T("toks", CMD_TOKS_REGISTER, 0),
    T("chardef", CMD_SHORTHAND_DEF, 0), T("mathchardef", CMD_SHORTHAND_DEF, 1),
    T("countdef", CMD_SHORTHAND_DEF, 2), T("dimendef", CMD_SHORTHAND_DEF, 3),
    T("skipdef", CMD_SHORTHAND_DEF, 4), T("muskipdef", CMD_SHORTHAND_DEF, 5),
    T("toksdef", CMD_SHORTHAND_DEF, 6),
    T("def", CMD_DEF, 0), T("gdef", CMD_DEF, 1), T("edef", CMD_DEF, 2), T("xdef", CMD_DEF, 3),
    T("long", CMD_PREFIX, 1), T("outer", CMD_PREFIX, 2), T("global", CMD_PREFIX, 4),
    E("protected", CMD_PREFIX, 8),
    T("let", CMD_LET, 0), T("futurelet", CMD_LET, 1),
    T("advance", CMD_ARITH, 0), T("multiply", CMD_ARITH, 1), T("divide", CMD_ARITH, 2),
    T("afterassignment", CMD_AFTER_ASSIGNMENT, 0), T("aftergroup", CMD_AFTER_GROUP, 0),
    T("begingroup", CMD_BEGIN_GROUP, 0), T("endgroup", CMD_END_GROUP, 0),
    T("ignorespaces", CMD_IGNORE_SPACES, 0),
    T("message", CMD_MESSAGE, 0), T("errmessage", CMD_MESSAGE, 1),
    T("batchmode", CMD_SET_INTERACTION, BATCH_MODE), T("nonstopmode", CMD_SET_INTERACTION, NONSTOP_MODE),
    T("scrollmode", CMD_SET_INTERACTION, SCROLL_MODE), T("errorstopmode", CMD_SET_INTERACTION, ERROR_STOP_MODE),
    T("show", CMD_SHOW, SHOW_CODE), T("showbox", CMD_SHOW, SHOW_BOX_CODE), T("showthe", CMD_SHOW, SHOW_THE_CODE),
    T("showlists", CMD_SHOW, SHOW_LISTS_CODE),
    E("showgroups", CMD_SHOW, SHOW_GROUPS), E("showtokens", CMD_SHOW, SHOW_TOKENS), E("showifs", CMD_SHOW, SHOW_IFS),
    T("openout", CMD_EXTENSION, 0), T("write", CMD_EXTENSION, 1), T("closeout", CMD_EXTENSION, 2),
    T("immediate", CMD_EXTENSION, 4),
    T("openin", CMD_IN_STREAM, 1), T("closein", CMD_IN_STREAM, 0),
    T("read", CMD_READ_TO_CS, 0), E("readline", CMD_READ_TO_CS, 1),
    T("nullfont", CMD_SET_FONT, 0),
    T("prevdepth", CMD_SET_AUX, 1), T("spacefactor", CMD_SET_AUX, 2),
    T("prevgraf", CMD_SET_PREV_GRAF, 0),
    T("pagegoal", CMD_SET_PAGE_DIMEN, 0), T("pagetotal", CMD_SET_PAGE_DIMEN, 1),
    T("pagestretch", CMD_SET_PAGE_DIMEN, 2), T("pagefilstretch", CMD_SET_PAGE_DIMEN, 3),
    T("pagefillstretch", CMD_SET_PAGE_DIMEN, 4), T("pagefilllstretch", CMD_SET_PAGE_DIMEN, 5),
    T("pageshrink", CMD_SET_PAGE_DIMEN, 6), T("pagedepth", CMD_SET_PAGE_DIMEN, 7),
    T("deadcycles", CMD_SET_PAGE_INT, 0), T("insertpenalties", CMD_SET_PAGE_INT, 1),
    E("interactionmode", CMD_SET_PAGE_INT, 2),
    T("wd", CMD_SET_BOX_DIMEN, 0), T("ht", CMD_SET_BOX_DIMEN, 1), T("dp", CMD_SET_BOX_DIMEN, 2),
    T("parshape", CMD_SET_SHAPE, 0),
    E("interlinepenalties", CMD_SET_SHAPE, 1), E("clubpenalties", CMD_SET_SHAPE, 2),
    E("widowpenalties", CMD_SET_SHAPE, 3), E("displaywidowpenalties", CMD_SET_SHAPE, 4),
    T("lastpenalty", CMD_LAST_ITEM, LI_LASTPENALTY), T("lastkern", CMD_LAST_ITEM, LI_LASTKERN),
    T("lastskip", CMD_LAST_ITEM, LI_LASTSKIP), T("inputlineno", CMD_LAST_ITEM, LI_INPUTLINENO),
    T("badness", CMD_LAST_ITEM, LI_BADNESS),
    E("eTeXversion", CMD_LAST_ITEM, LI_ETEXVERSION), E("currentgrouplevel", CMD_LAST_ITEM, LI_CURRENTGROUPLEVEL),
    E("currentgrouptype", CMD_LAST_ITEM, LI_CURRENTGROUPTYPE), E("currentiflevel", CMD_LAST_ITEM, LI_CURRENTIFLEVEL),
    E("currentiftype", CMD_LAST_ITEM, LI_CURRENTIFTYPE), E("currentifbranch", CMD_LAST_ITEM, LI_CURRENTIFBRANCH),
    E("fontcharwd", CMD_LAST_ITEM, LI_FONTCHARWD), E("fontcharht", CMD_LAST_ITEM, LI_FONTCHARHT),
    E("fontchardp", CMD_LAST_ITEM, LI_FONTCHARDP), E("fontcharic", CMD_LAST_ITEM, LI_FONTCHARIC),
    E("parshapelength", CMD_LAST_ITEM, LI_PARSHAPELENGTH), E("parshapeindent", CMD_LAST_ITEM, LI_PARSHAPEINDENT),
    E("parshapedimen", CMD_LAST_ITEM, LI_PARSHAPEDIMEN),
    E("numexpr", CMD_LAST_ITEM, LI_NUMEXPR), E("dimexpr", CMD_LAST_ITEM, LI_DIMEXPR),
    E("glueexpr", CMD_LAST_ITEM, LI_GLUEEXPR), E("muexpr", CMD_LAST_ITEM, LI_MUEXPR),
    E("gluestretchorder", CMD_LAST_ITEM, LI_GLUESTRETCHORDER), E("glueshrinkorder", CMD_LAST_ITEM, LI_GLUESHRINKORDER),
    E("gluestretch", CMD_LAST_ITEM, LI_GLUESTRETCH), E("glueshrink", CMD_LAST_ITEM, LI_GLUESHRINK),
    E("mutoglue", CMD_LAST_ITEM, LI_MUTOGLUE), E("gluetomu", CMD_LAST_ITEM, LI_GLUETOMU),
    E("lastnodetype", CMD_LAST_ITEM, LI_LASTNODETYPE),
    P("pdftexversion", CMD_LAST_ITEM, LI_PDFTEXVERSION), P("pdfshellescape", CMD_LAST_ITEM, LI_PDFSHELLESCAPE),
    P("pdfrandomseed", CMD_LAST_ITEM, LI_PDFRANDOMSEED), P("pdfelapsedtime", CMD_LAST_ITEM, LI_PDFELAPSEDTIME),
    P("pdflastobj", CMD_LAST_ITEM, LI_PDFLASTOBJ), P("pdflastxform", CMD_LAST_ITEM, LI_PDFLASTXFORM),
    P("pdflastximage", CMD_LAST_ITEM, LI_PDFLASTXIMAGE), P("pdflastximagepages", CMD_LAST_ITEM, LI_PDFLASTXIMAGEPAGES),
    P("pdflastannot", CMD_LAST_ITEM, LI_PDFLASTANNOT), P("pdflastxpos", CMD_LAST_ITEM, LI_PDFLASTXPOS),
    P("pdflastypos", CMD_LAST_ITEM, LI_PDFLASTYPOS), P("pdflastlink", CMD_LAST_ITEM, LI_PDFLASTLINK),
    P("pdflastximagecolordepth", CMD_LAST_ITEM, LI_PDFLASTXIMAGECOLORDEPTH), P("pdfretval", CMD_LAST_ITEM, LI_PDFRETVAL),
    T("fontdimen", CMD_ASSIGN_FONT_DIMEN, 0), T("hyphenchar", CMD_ASSIGN_FONT_INT, 0),
    T("skewchar", CMD_ASSIGN_FONT_INT, 1),
    P("lpcode", CMD_ASSIGN_FONT_INT, FIC_LP), P("rpcode", CMD_ASSIGN_FONT_INT, FIC_RP), P("efcode", CMD_ASSIGN_FONT_INT, FIC_EF),
    P("knbscode", CMD_ASSIGN_FONT_INT, FIC_KNBS), P("stbscode", CMD_ASSIGN_FONT_INT, FIC_STBS), P("shbscode", CMD_ASSIGN_FONT_INT, FIC_SHBS),
    P("knbccode", CMD_ASSIGN_FONT_INT, FIC_KNBC), P("knaccode", CMD_ASSIGN_FONT_INT, FIC_KNAC), P("tagcode", CMD_ASSIGN_FONT_INT, FIC_TAG),
    P("pdfcopyfont", CMD_DEF_FONT, 1), P("letterspacefont", CMD_DEF_FONT, 2),
    P("pdffontexpand", CMD_EXTENSION, 40), P("pdfnoligatures", CMD_EXTENSION, 41),
    P("pdffontattr", CMD_EXTENSION, 42), P("pdfnobuiltintounicode", CMD_EXTENSION, 43),
    P("pdffontsize", CMD_CONVERT, CONV_PDFFONTSIZE), P("leftmarginkern", CMD_CONVERT, CONV_LEFTMARGINKERN), P("rightmarginkern", CMD_CONVERT, CONV_RIGHTMARGINKERN),
    T("lowercase", CMD_CASE_SHIFT, REGION_LCCODE), T("uppercase", CMD_CASE_SHIFT, REGION_UCCODE),
    T("setbox", CMD_SET_BOX, 0), T("font", CMD_DEF_FONT, 0),
    T("hskip", CMD_HSKIP, SKIP_CODE), T("hfil", CMD_HSKIP, FIL_CODE), T("hfill", CMD_HSKIP, FILL_CODE),
    T("hss", CMD_HSKIP, SS_CODE), T("hfilneg", CMD_HSKIP, FIL_NEG_CODE),
    T("vskip", CMD_VSKIP, SKIP_CODE), T("vfil", CMD_VSKIP, FIL_CODE), T("vfill", CMD_VSKIP, FILL_CODE),
    T("vss", CMD_VSKIP, SS_CODE), T("vfilneg", CMD_VSKIP, FIL_NEG_CODE),
    T("kern", CMD_KERN, SUB_EXPLICIT), T("hrule", CMD_HRULE, 0), T("vrule", CMD_VRULE, 0),
    T("box", CMD_MAKE_BOX, BC_BOX), T("copy", CMD_MAKE_BOX, BC_COPY), T("lastbox", CMD_MAKE_BOX, BC_LASTBOX),
    T("vsplit", CMD_MAKE_BOX, BC_VSPLIT), T("vtop", CMD_MAKE_BOX, BC_VTOP), T("vbox", CMD_MAKE_BOX, BC_VBOX),
    T("hbox", CMD_MAKE_BOX, BC_HBOX),
    T("moveleft", CMD_HMOVE, 1), T("moveright", CMD_HMOVE, 0), T("raise", CMD_VMOVE, 1), T("lower", CMD_VMOVE, 0),
    T("leaders", CMD_LEADER_SHIP, SUB_A_LEADERS), T("cleaders", CMD_LEADER_SHIP, SUB_C_LEADERS),
    T("xleaders", CMD_LEADER_SHIP, SUB_X_LEADERS), T("shipout", CMD_LEADER_SHIP, SUB_A_LEADERS - 1),
    T("penalty", CMD_BREAK_PENALTY, 0),
    T("unpenalty", CMD_REMOVE_ITEM, N_PENALTY), T("unkern", CMD_REMOVE_ITEM, N_KERN), T("unskip", CMD_REMOVE_ITEM, N_GLUE),
    T("unhbox", CMD_UN_HBOX, BC_BOX), T("unhcopy", CMD_UN_HBOX, BC_COPY),
    T("unvbox", CMD_UN_VBOX, BC_BOX), T("unvcopy", CMD_UN_VBOX, BC_COPY),
    T("mark", CMD_MARK, 0), E("marks", CMD_MARK, 5), T("insert", CMD_INSERT, 0), T("vadjust", CMD_VADJUST, 0),
    T("/", CMD_ITAL_CORR, 0), T("accent", CMD_ACCENT, 0), T("discretionary", CMD_DISCRETIONARY, 0),
    T("-", CMD_DISCRETIONARY, 1), T("char", CMD_CHAR_NUM, 0), T("noboundary", CMD_NO_BOUNDARY, 0),
    T(" ", CMD_EX_SPACE, 0), T("special", CMD_EXTENSION, 3), T("setlanguage", CMD_EXTENSION, 5),
    T("indent", CMD_START_PAR, 1), P("quitvmode", CMD_START_PAR, 2), T("noindent", CMD_START_PAR, 0),
    T("hyphenation", CMD_HYPH_DATA, 0), T("patterns", CMD_HYPH_DATA, 1),
    T("endcsname", CMD_END_CS_NAME, 0),

    /* expandable */
    T("input", CMD_INPUT, 0), T("endinput", CMD_INPUT, 1), E("scantokens", CMD_INPUT, 2),
    T("topmark", CMD_TOP_BOT_MARK, 0), T("firstmark", CMD_TOP_BOT_MARK, 1), T("botmark", CMD_TOP_BOT_MARK, 2),
    T("splitfirstmark", CMD_TOP_BOT_MARK, 3), T("splitbotmark", CMD_TOP_BOT_MARK, 4),
    E("topmarks", CMD_TOP_BOT_MARK, 5), E("firstmarks", CMD_TOP_BOT_MARK, 6), E("botmarks", CMD_TOP_BOT_MARK, 7),
    E("splitfirstmarks", CMD_TOP_BOT_MARK, 8), E("splitbotmarks", CMD_TOP_BOT_MARK, 9),
    T("expandafter", CMD_EXPAND_AFTER, 0), E("unless", CMD_EXPAND_AFTER, 1),
    T("noexpand", CMD_NO_EXPAND, 0), T("csname", CMD_CSNAME, 0),
    T("number", CMD_CONVERT, CONV_NUMBER), T("romannumeral", CMD_CONVERT, CONV_ROMAN),
    T("string", CMD_CONVERT, CONV_STRING), T("meaning", CMD_CONVERT, CONV_MEANING),
    T("fontname", CMD_CONVERT, CONV_FONTNAME), T("jobname", CMD_CONVERT, CONV_JOBNAME),
    E("eTeXrevision", CMD_CONVERT, CONV_ETEXREVISION),
    P("pdftexrevision", CMD_CONVERT, CONV_PDFTEXREVISION), P("pdftexbanner", CMD_CONVERT, CONV_PDFTEXBANNER),
    /* (pdfTeX's old name of \pdfminorversion: the same parameter, which \show calls \pdfminorversion) */
    P("pdfoptionpdfminorversion", CMD_ASSIGN_INT, CELL(REGION_INT, INT_PDFMINORVERSION)),
    P("pdfstrcmp", CMD_CONVERT, CONV_PDFSTRCMP), P("pdfescapestring", CMD_CONVERT, CONV_PDFESCAPESTRING),
    P("pdfescapename", CMD_CONVERT, CONV_PDFESCAPENAME), P("pdfescapehex", CMD_CONVERT, CONV_PDFESCAPEHEX),
    P("pdfunescapehex", CMD_CONVERT, CONV_PDFUNESCAPEHEX), P("pdfmdfivesum", CMD_CONVERT, CONV_PDFMDFIVESUM),
    P("pdffilesize", CMD_CONVERT, CONV_PDFFILESIZE), P("pdffilemoddate", CMD_CONVERT, CONV_PDFFILEMODDATE),
    P("pdffiledump", CMD_CONVERT, CONV_PDFFILEDUMP), P("pdfcreationdate", CMD_CONVERT, CONV_PDFCREATIONDATE),
    P("pdfuniformdeviate", CMD_CONVERT, CONV_PDFUNIFORMDEVIATE), P("pdfnormaldeviate", CMD_CONVERT, CONV_PDFNORMALDEVIATE),
    P("expanded", CMD_CONVERT, CONV_EXPANDED), P("pdfprimitive", CMD_CONVERT, CONV_PDFPRIMITIVE),
    T("the", CMD_THE, 0), E("unexpanded", CMD_THE, 1), E("detokenize", CMD_THE, SHOW_TOKENS),
    T("if", CMD_IF_TEST, IF_CHAR_CODE), T("ifcat", CMD_IF_TEST, IF_CAT_CODE), T("ifnum", CMD_IF_TEST, IF_INT_CODE),
    T("ifdim", CMD_IF_TEST, IF_DIM_CODE), T("ifodd", CMD_IF_TEST, IF_ODD_CODE),
    T("ifvmode", CMD_IF_TEST, IF_VMODE_CODE), T("ifhmode", CMD_IF_TEST, IF_HMODE_CODE),
    T("ifmmode", CMD_IF_TEST, IF_MMODE_CODE), T("ifinner", CMD_IF_TEST, IF_INNER_CODE),
    T("ifvoid", CMD_IF_TEST, IF_VOID_CODE), T("ifhbox", CMD_IF_TEST, IF_HBOX_CODE),
    T("ifvbox", CMD_IF_TEST, IF_VBOX_CODE), T("ifx", CMD_IF_TEST, IFX_CODE), T("ifeof", CMD_IF_TEST, IF_EOF_CODE),
    T("iftrue", CMD_IF_TEST, IF_TRUE_CODE), T("iffalse", CMD_IF_TEST, IF_FALSE_CODE),
    T("ifcase", CMD_IF_TEST, IF_CASE_CODE),
    E("ifdefined", CMD_IF_TEST, IF_DEF_CODE), E("ifcsname", CMD_IF_TEST, IF_CS_CODE),
    E("iffontchar", CMD_IF_TEST, IF_FONT_CHAR_CODE),
    E("ifincsname", CMD_IF_TEST, IF_IN_CSNAME_CODE), P("ifpdfprimitive", CMD_IF_TEST, IF_PDFPRIMITIVE_CODE),
    E("ifpdfabsnum", CMD_IF_TEST, IF_PDFABSNUM_CODE), E("ifpdfabsdim", CMD_IF_TEST, IF_PDFABSDIM_CODE),
    T("fi", CMD_FI_OR_ELSE, FI_CODE), T("else", CMD_FI_OR_ELSE, ELSE_CODE), T("or", CMD_FI_OR_ELSE, OR_CODE),
    /* math (M6) */
    T("mathchar", CMD_MATH_CHAR_NUM, 0), T("delimiter", CMD_DELIM_NUM, 0),
    T("mathord", CMD_MATH_COMP, N_ORD), T("mathop", CMD_MATH_COMP, N_OP), T("mathbin", CMD_MATH_COMP, N_BIN),
    T("mathrel", CMD_MATH_COMP, N_REL), T("mathopen", CMD_MATH_COMP, N_OPEN), T("mathclose", CMD_MATH_COMP, N_CLOSE),
    T("mathpunct", CMD_MATH_COMP, N_PUNCT), T("mathinner", CMD_MATH_COMP, N_INNER),
    T("underline", CMD_MATH_COMP, N_UNDER), T("overline", CMD_MATH_COMP, N_OVER),
    T("displaylimits", CMD_LIMIT_SWITCH, LIMITS_DEFAULT), T("limits", CMD_LIMIT_SWITCH, LIMITS_ON),
    T("nolimits", CMD_LIMIT_SWITCH, LIMITS_OFF),
    T("above", CMD_ABOVE, 0), T("over", CMD_ABOVE, 1), T("atop", CMD_ABOVE, 2),
    T("abovewithdelims", CMD_ABOVE, 3), T("overwithdelims", CMD_ABOVE, 4), T("atopwithdelims", CMD_ABOVE, 5),
    T("left", CMD_LEFT_RIGHT, N_LEFT), T("right", CMD_LEFT_RIGHT, N_RIGHT), E("middle", CMD_LEFT_RIGHT, MIDDLE_NOAD),
    T("displaystyle", CMD_MATH_STYLE, 0), T("textstyle", CMD_MATH_STYLE, 2), T("scriptstyle", CMD_MATH_STYLE, 4),
    T("scriptscriptstyle", CMD_MATH_STYLE, 6),
    T("mathchoice", CMD_MATH_CHOICE, 0), T("nonscript", CMD_NON_SCRIPT, 0), T("vcenter", CMD_VCENTER, 0),
    T("mathaccent", CMD_MATH_ACCENT, 0), T("radical", CMD_RADICAL, 0),
    T("eqno", CMD_EQ_NO, 0), T("leqno", CMD_EQ_NO, 1),
    T("mskip", CMD_MSKIP, MSKIP_CODE), T("mkern", CMD_MKERN, SUB_MU_GLUE),

    /* alignments (M7); the names also stay in the unimplemented table below, which skips every name found here */
    T("halign", CMD_HALIGN, 0), T("valign", CMD_VALIGN, 0), T("noalign", CMD_NO_ALIGN, 0), T("omit", CMD_OMIT, 0),
    T("span", CAT_TAB_MARK, SPAN_CODE), T("cr", CAT_CAR_RET, CR_CODE), T("crcr", CAT_CAR_RET, CR_CR_CODE),

    /* pages (M8), in a block of their own */
    E("pagediscards", CMD_UN_VBOX, BC_LASTBOX), E("splitdiscards", CMD_UN_VBOX, BC_VSPLIT),
    P("pdfliteral", CMD_EXTENSION, 6), P("pdfsave", CMD_EXTENSION, 7), P("pdfrestore", CMD_EXTENSION, 8),
    P("pdfsetmatrix", CMD_EXTENSION, 9), P("pdfinfo", CMD_EXTENSION, 10), P("pdfcatalog", CMD_EXTENSION, 11), P("pdfglyphtounicode", CMD_EXTENSION, 12), P("pdfsetrandomseed", CMD_EXTENSION, 13), P("pdfresettimer", CMD_EXTENSION, 14),
    P("pdfcolorstack", CMD_EXTENSION, 15), P("pdfcolorstackinit", CMD_CONVERT, CONV_PDFCOLORSTACKINIT),
    P("pdfobj", CMD_EXTENSION, 16), P("pdfrefobj", CMD_EXTENSION, 17), P("pdfxform", CMD_EXTENSION, 18), P("pdfrefxform", CMD_EXTENSION, 19),
    P("pdfximage", CMD_EXTENSION, 20), P("pdfrefximage", CMD_EXTENSION, 21), P("pdfannot", CMD_EXTENSION, 22), P("pdfnames", CMD_EXTENSION, 31), P("pdftrailer", CMD_EXTENSION, 32), P("pdfmapfile", CMD_EXTENSION, 33), P("pdfmapline", CMD_EXTENSION, 34), P("pdfstartlink", CMD_EXTENSION, 23),
    P("pdfendlink", CMD_EXTENSION, 24), P("pdfoutline", CMD_EXTENSION, 25), P("pdfdest", CMD_EXTENSION, 26), P("pdfsavepos", CMD_EXTENSION, 30),
    P("pdfrunninglinkoff", CMD_EXTENSION, 38), P("pdfrunninglinkon", CMD_EXTENSION, 39), P("pdfpageref", CMD_CONVERT, CONV_PDFPAGEREF), P("pdfmatch", CMD_CONVERT, CONV_PDFMATCH), P("pdflastmatch", CMD_CONVERT, CONV_PDFLASTMATCH),

    /* Unicode documents (xetex.c, docs/tex-core-roadmap.md 5.92): XeTeX's own primitives, and the names it gives the pdfTeX primitives it
     * has without their "pdf" */
    X("XeTeXversion", CMD_LAST_ITEM, LI_XETEXVERSION), X("XeTeXrevision", CMD_CONVERT, CONV_XETEXREVISION),
    X("Uchar", CMD_CONVERT, CONV_UCHAR), X("Ucharcat", CMD_CONVERT, CONV_UCHARCAT),
    X("Umathcode", CMD_XETEX_CODE, XC_UMATHCODE), X("XeTeXmathcode", CMD_XETEX_CODE, XC_UMATHCODE),
    X("Umathcodenum", CMD_XETEX_CODE, XC_UMATHCODENUM), X("XeTeXmathcodenum", CMD_XETEX_CODE, XC_UMATHCODENUM),
    X("Udelcode", CMD_XETEX_CODE, XC_UDELCODE), X("XeTeXdelcode", CMD_XETEX_CODE, XC_UDELCODE),
    X("Udelcodenum", CMD_XETEX_CODE, XC_UDELCODENUM), X("XeTeXdelcodenum", CMD_XETEX_CODE, XC_UDELCODENUM),
    X("XeTeXcharclass", CMD_XETEX_CODE, XC_CHARCLASS), X("XeTeXinterchartoks", CMD_XETEX_CODE, XC_INTERCHARTOKS),
    X("Umathchardef", CMD_SHORTHAND_DEF, 7), X("XeTeXmathchardef", CMD_SHORTHAND_DEF, 7),
    X("Umathcharnumdef", CMD_SHORTHAND_DEF, 8), X("XeTeXmathcharnumdef", CMD_SHORTHAND_DEF, 8),
    X("Umathchar", CMD_XETEX_MATH_CHAR, 0), X("XeTeXmathchar", CMD_XETEX_MATH_CHAR, 0),
    X("Umathcharnum", CMD_XETEX_MATH_CHAR, 1), X("XeTeXmathcharnum", CMD_XETEX_MATH_CHAR, 1),
    X("Udelimiter", CMD_DELIM_NUM, 1), X("XeTeXdelimiter", CMD_DELIM_NUM, 1),
    X("Uradical", CMD_RADICAL, 1), X("XeTeXradical", CMD_RADICAL, 1),
    X("Umathaccent", CMD_MATH_ACCENT, 1), X("XeTeXmathaccent", CMD_MATH_ACCENT, 1),
    X("XeTeXinputencoding", CMD_XETEX_EXT, XE_INPUTENCODING), X("XeTeXdefaultencoding", CMD_XETEX_EXT, XE_DEFAULTENCODING),
    X("XeTeXlinebreaklocale", CMD_XETEX_EXT, XE_LINEBREAKLOCALE), X("XeTeXglyph", CMD_XETEX_EXT, XE_GLYPH),
    X("XeTeXpicfile", CMD_XETEX_EXT, XE_PICFILE), X("XeTeXpdffile", CMD_XETEX_EXT, XE_PDFFILE),
    X("XeTeXcountglyphs", CMD_LAST_ITEM, LI_XETEXCOUNTGLYPHS), X("XeTeXfonttype", CMD_LAST_ITEM, LI_XETEXFONTTYPE),
    X("XeTeXfirstfontchar", CMD_LAST_ITEM, LI_XETEXFIRSTFONTCHAR), X("XeTeXlastfontchar", CMD_LAST_ITEM, LI_XETEXLASTFONTCHAR),
    X("XeTeXOTcountscripts", CMD_LAST_ITEM, LI_XETEXOTCOUNTSCRIPTS), X("XeTeXOTcountlanguages", CMD_LAST_ITEM, LI_XETEXOTCOUNTLANGUAGES),
    X("XeTeXOTcountfeatures", CMD_LAST_ITEM, LI_XETEXOTCOUNTFEATURES), X("XeTeXOTscripttag", CMD_LAST_ITEM, LI_XETEXOTSCRIPTTAG),
    X("XeTeXOTlanguagetag", CMD_LAST_ITEM, LI_XETEXOTLANGUAGETAG), X("XeTeXOTfeaturetag", CMD_LAST_ITEM, LI_XETEXOTFEATURETAG),
    X("XeTeXcharglyph", CMD_LAST_ITEM, LI_XETEXCHARGLYPH), X("XeTeXglyphindex", CMD_LAST_ITEM, LI_XETEXGLYPHINDEX),
    X("XeTeXglyphbounds", CMD_LAST_ITEM, LI_XETEXGLYPHBOUNDS), X("XeTeXglyphname", CMD_CONVERT, CONV_XETEXGLYPHNAME),
    X("strcmp", CMD_CONVERT, CONV_PDFSTRCMP), X("mdfivesum", CMD_CONVERT, CONV_PDFMDFIVESUM),
    X("filesize", CMD_CONVERT, CONV_PDFFILESIZE), X("filemoddate", CMD_CONVERT, CONV_PDFFILEMODDATE),
    X("filedump", CMD_CONVERT, CONV_PDFFILEDUMP), X("creationdate", CMD_CONVERT, CONV_PDFCREATIONDATE),
    X("uniformdeviate", CMD_CONVERT, CONV_PDFUNIFORMDEVIATE), X("normaldeviate", CMD_CONVERT, CONV_PDFNORMALDEVIATE),
    X("shellescape", CMD_LAST_ITEM, LI_PDFSHELLESCAPE), X("elapsedtime", CMD_LAST_ITEM, LI_PDFELAPSEDTIME),
    X("setrandomseed", CMD_EXTENSION, 13), X("resettimer", CMD_EXTENSION, 14),
    X("ifprimitive", CMD_IF_TEST, IF_PDFPRIMITIVE_CODE), X("primitive", CMD_CONVERT, CONV_PDFPRIMITIVE),
};

/* The primitives of pdfTeX that XeTeX does not have (XeTeX 0.999998 of TeX Live 2026, found by asking its INITEX for every name):
 * A Unicode document leaves them undefined, as packages tell the engines apart by them. */
static const char *const pdftex_only[] = {
    "efcode", "ifpdfabsdim", "ifpdfabsnum", "ifpdfprimitive", "knaccode", "knbccode", "knbscode", "letterspacefont",
    "pdfadjustinterwordglue", "pdfadjustspacing", "pdfannot", "pdfappendkern", "pdfcatalog", "pdfcolorstack", "pdfcolorstackinit",
    "pdfcompresslevel", "pdfcopyfont", "pdfcreationdate", "pdfdecimaldigits", "pdfdest", "pdfdestmargin", "pdfdraftmode",
    "pdfeachlinedepth", "pdfeachlineheight", "pdfelapsedtime", "pdfendlink", "pdfendthread", "pdfescapehex", "pdfescapename",
    "pdfescapestring", "pdffakespace", "pdffiledump", "pdffilemoddate", "pdffilesize", "pdffirstlineheight", "pdffontattr",
    "pdffontexpand", "pdffontname", "pdffontobjnum", "pdffontsize", "pdfgamma", "pdfgentounicode", "pdfglyphtounicode",
    "pdfhorigin", "pdfignoreddimen", "pdfimageapplygamma", "pdfimagegamma", "pdfimagehicolor", "pdfimageresolution",
    "pdfincludechars", "pdfinclusioncopyfonts", "pdfinclusionerrorlevel", "pdfinfo", "pdfinfoomitdate", "pdfinsertht",
    "pdfinterwordspaceoff", "pdfinterwordspaceon", "pdflastannot", "pdflastlinedepth", "pdflastlink", "pdflastmatch", "pdflastobj",
    "pdflastxform", "pdflastximage", "pdflastximagecolordepth", "pdflastximagepages", "pdflinkmargin", "pdfliteral",
    "pdfmajorversion", "pdfmapfile", "pdfmapline", "pdfmatch", "pdfmdfivesum", "pdfminorversion", "pdfmovechars", "pdfnames",
    "pdfnobuiltintounicode", "pdfnoligatures", "pdfnormaldeviate", "pdfobj", "pdfobjcompresslevel", "pdfomitcharset", "pdfoutline",
    "pdfoutput", "pdfpageattr", "pdfpagebox", "pdfpageref", "pdfpageresources", "pdfpagesattr", "pdfpkmode", "pdfpkresolution",
    "pdfprependkern", "pdfprimitive", "pdfprotrudechars", "pdfptexuseunderscore", "pdfpxdimen", "pdfrandomseed", "pdfrefobj",
    "pdfrefxform", "pdfrefximage", "pdfresettimer", "pdfrestore", "pdfretval", "pdfrunninglinkoff", "pdfrunninglinkon", "pdfsave",
    "pdfsetmatrix", "pdfsetrandomseed", "pdfshellescape", "pdfstartlink", "pdfstartthread", "pdfstrcmp",
    "pdfsuppressptexinfo", "pdfsuppresswarningdupdest", "pdfsuppresswarningdupmap", "pdfsuppresswarningpagegroup", "pdftexbanner",
    "pdftexrevision", "pdftexversion", "pdfthread", "pdfthreadmargin", "pdftracingfonts", "pdftrailer", "pdftrailerid",
    "pdfunescapehex", "pdfuniformdeviate", "pdfuniqueresname", "pdfvorigin", "pdfxform", "pdfxformname", "pdfximage",
    "pdfximagebbox", "quitvmode", "shbscode", "stbscode", "tagcode",
    "pdfforcepagebox", "pdfomitinfodict", "pdfomitprocset", "pdfoptionalwaysusepdfpagebox", "pdfoptionpdfinclusionerrorlevel",
    "pdfoptionpdfminorversion", "pdfsnaprefpoint", "pdfsnapy", "pdfsnapycomp", "pdfspacefont",
};

/* XeTeX's primitives that are not implemented yet: an explicit error naming the primitive (Unicode documents only). */
static const char *const unimplemented_xetex[] = {
    "XeTeXcountvariations", "XeTeXvariation", "XeTeXfindvariationbyname", "XeTeXvariationmin",
    "XeTeXvariationmax", "XeTeXvariationdefault", "XeTeXcountfeatures", "XeTeXfeaturecode", "XeTeXfindfeaturebyname",
    "XeTeXisexclusivefeature", "XeTeXcountselectors", "XeTeXselectorcode", "XeTeXfindselectorbyname", "XeTeXisdefaultselector",
    "XeTeXvariationname", "XeTeXfeaturename", "XeTeXselectorname", "XeTeXpdfpagecount",
    "suppressfontnotfounderror_",
};

/* Primitives that exist but are not implemented yet: using one is an explicit "not implemented"
 * error. The census lists these. Every primitive of TeX itself is implemented. */
static const char *const unimplemented_etex[] = {
    "beginL", "beginR", "endL", "endR",
};
static const char *const unimplemented_pdf[] = {
        "pdfthread", "pdfstartthread", "pdfendthread",
    "pdfinterwordspaceon", "pdfinterwordspaceoff", "pdffakespace",
    "pdffontname", "pdffontobjnum", "pdfincludechars",
    "pdfxformname", "pdfinsertht", "pdfomitcharset", "pdfptexuseunderscore", "pdftrailerid", "pdfximagebbox",
    "pdfsnaprefpoint", "pdfsnapy", "pdfsnapycomp", "pdfspacefont",
    "pdfprotrudechars_", "partokenname",
    "pdfpagebox_", "pdfliteral_",
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Is `name` implemented, that is in the table above? The unimplemented tables list names the other milestones add. */
static bool in_prims(const char *name) {
    for (size_t i = 0; i < COUNT(prims); ++i)
        if (!strcmp(prims[i].name, name)) return true;
    return false;
}

static NameId register_name(TexState *s, const char *name, int cmd, long chr) {
    NameId id = name_lookup(&s->names, (const uint8_t *)name, strlen(name));
    cell_set(s, CELL(REGION_MEANING, id), MEANING_MAKE(cmd, chr), true);
    return id;
}

static bool pdftex_only_name(const char *name) {
    for (size_t i = 0; i < COUNT(pdftex_only); ++i) {
        if (!strcmp(pdftex_only[i], name)) {
            return true;
        }
    }
    return false;
}

/* Whether a primitive of `set` called `name` exists in this run: e-TeX's in extended mode, XeTeX's in XeTeX's extended mode, and in
 * a Unicode document none of the pdfTeX primitives XeTeX does not have. */
static bool prim_enabled(const TexState *s, int set, const char *name) {
    switch (set) {
    case SET_TEX:
        break;
    case SET_ETEX:
        if (!s->etex_mode) {
            return false;
        }
        break;
    case SET_PDF:
        break;
    case SET_XETEX:
        return s->unicode && s->etex_mode;
    }
    if (s->unicode && pdftex_only_name(name)) {
        return false;
    }
    return true;
}

void primitives_init(TexState *s) {
    for (size_t i = 0; i < COUNT(prims); ++i)
        if (prim_enabled(s, prims[i].set, prims[i].name)) register_name(s, prims[i].name, prims[i].cmd, prims[i].chr);
#define REG_INT(id, name, def, set) if (prim_enabled(s, set, name)) register_name(s, name, CMD_ASSIGN_INT, CELL(REGION_INT, INT_##id));
#define REG_DIMEN(id, name, def, set) if (prim_enabled(s, set, name)) register_name(s, name, CMD_ASSIGN_DIMEN, CELL(REGION_DIMEN, DIMEN_##id));
#define REG_GLUE(id, name, def, set) if (prim_enabled(s, set, name)) register_name(s, name, CMD_ASSIGN_GLUE, CELL(REGION_GLUE, GLUE_##id));
#define REG_MUGLUE(id, name, def, set) if (prim_enabled(s, set, name)) register_name(s, name, CMD_ASSIGN_MU_GLUE, CELL(REGION_MUGLUE, MUGLUE_##id));
#define REG_TOKS(id, name, def, set) if (prim_enabled(s, set, name)) register_name(s, name, CMD_ASSIGN_TOKS, CELL(REGION_TOKS, TOKS_##id));
    INT_PARAMS(REG_INT)
    DIMEN_PARAMS(REG_DIMEN)
    GLUE_PARAMS(REG_GLUE)
    MUGLUE_PARAMS(REG_MUGLUE)
    TOKS_PARAMS(REG_TOKS)
    if (s->etex_mode)
        for (size_t i = 0; i < COUNT(unimplemented_etex); ++i)
            register_name(s, unimplemented_etex[i], CMD_UNIMPLEMENTED, (long)(1000 + i));
    for (size_t i = 0; i < COUNT(unimplemented_pdf); ++i)
        if (unimplemented_pdf[i][strlen(unimplemented_pdf[i]) - 1] != '_' && !(s->unicode && pdftex_only_name(unimplemented_pdf[i])))
            register_name(s, unimplemented_pdf[i], CMD_UNIMPLEMENTED, (long)(2000 + i));
    if (s->unicode && s->etex_mode) {
        for (size_t i = 0; i < COUNT(unimplemented_xetex); ++i) {
            if (unimplemented_xetex[i][strlen(unimplemented_xetex[i]) - 1] != '_' && !in_prims(unimplemented_xetex[i])) {
                register_name(s, unimplemented_xetex[i], CMD_UNIMPLEMENTED, (long)(3000 + i));
            }
        }
    }
}

static const char *param_name(int cmd, long chr) {
    Cell cell = (Cell)chr;
    int index = (int)CELL_INDEX(cell);
    (void)cmd;
    switch (CELL_REGION(cell)) {
#define CASE_NAME(id, name, def, set) if (index == INT_##id) return name;
    case REGION_INT: INT_PARAMS(CASE_NAME) break;
#undef CASE_NAME
#define CASE_NAME(id, name, def, set) if (index == DIMEN_##id) return name;
    case REGION_DIMEN: DIMEN_PARAMS(CASE_NAME) break;
#undef CASE_NAME
#define CASE_NAME(id, name, def, set) if (index == GLUE_##id) return name;
    case REGION_GLUE: GLUE_PARAMS(CASE_NAME) break;
#undef CASE_NAME
#define CASE_NAME(id, name, def, set) if (index == MUGLUE_##id) return name;
    case REGION_MUGLUE: MUGLUE_PARAMS(CASE_NAME) break;
#undef CASE_NAME
#define CASE_NAME(id, name, def, set) if (index == TOKS_##id) return name;
    case REGION_TOKS: TOKS_PARAMS(CASE_NAME) break;
#undef CASE_NAME
    default: break;
    }
    return NULL;
}

const char *prim_name(int cmd, long chr) {
    if (cmd == CMD_UNIMPLEMENTED) {
        if (chr >= 3000) return unimplemented_xetex[chr - 3000];
        if (chr >= 2000) return unimplemented_pdf[chr - 2000];
        if (chr >= 1000) return unimplemented_etex[chr - 1000];
        return NULL;                        /* (no primitive of TeX itself is unimplemented) */
    }
    if (cmd >= CMD_ASSIGN_INT && cmd <= CMD_ASSIGN_TOKS) return param_name(cmd, chr);
    for (size_t i = 0; i < COUNT(prims); ++i)
        if (prims[i].cmd == cmd && prims[i].chr == chr) return prims[i].name;
    return NULL;
}

/* The name of a primitive as this run has it: in a Unicode document the name XeTeX gives a primitive it shares with pdfTeX. */
static const char *prim_name_in(const TexState *s, int cmd, long chr) {
    if (cmd == CMD_UNIMPLEMENTED || (cmd >= CMD_ASSIGN_INT && cmd <= CMD_ASSIGN_TOKS)) {
        return prim_name(cmd, chr);
    }
    for (size_t i = 0; i < COUNT(prims); ++i) {
        if (prims[i].cmd == cmd && prims[i].chr == chr && prim_enabled(s, prims[i].set, prims[i].name)) {
            return prims[i].name;
        }
    }
    return prim_name(cmd, chr);
}

void print_mode(TexState *s, int mode) {
    if (mode > 0) print_str(s, mode == VMODE_ID ? "vertical" : mode == HMODE_ID ? "horizontal" : "display math");
    else if (mode == 0) print_str(s, "no");
    else print_str(s, mode == -VMODE_ID ? "internal vertical" : mode == -HMODE_ID ? "restricted horizontal" : "math");
    print_str(s, " mode");
}

static void chr_cmd(TexState *s, const char *text, long chr) {
    print_str(s, text);
    if (chr >= 0 && chr <= max_char_code(s)) print_code(s, (int)chr);
    else { print_char(s, '['); if (chr < 0) print_int(s, chr); else print_hex(s, chr); print_char(s, ']'); }
}

void print_cmd_chr(TexState *s, int cmd, long chr) {
    switch (cmd) {
    case CAT_LEFT_BRACE: chr_cmd(s, "begin-group character ", chr); return;
    case CAT_RIGHT_BRACE: chr_cmd(s, "end-group character ", chr); return;
    case CAT_MATH_SHIFT: chr_cmd(s, "math shift character ", chr); return;
    case CAT_MAC_PARAM: chr_cmd(s, "macro parameter character ", chr); return;
    case CAT_SUP_MARK: chr_cmd(s, "superscript character ", chr); return;
    case CAT_SUB_MARK: chr_cmd(s, "subscript character ", chr); return;
    case CAT_TAB_MARK:
        if (chr == SPAN_CODE) print_esc_lit(s, "span"); else chr_cmd(s, "alignment tab character ", chr);
        return;
    case CAT_CAR_RET:
        if (chr == CR_CODE) print_esc_lit(s, "cr"); else print_esc_lit(s, "crcr");
        return;
    case CAT_SPACER: chr_cmd(s, "blank space ", chr); return;
    case CAT_LETTER: chr_cmd(s, "the letter ", chr); return;
    case CAT_OTHER: chr_cmd(s, "the character ", chr); return;
    case CMD_UNDEFINED: print_str(s, "undefined"); return;
    case CMD_ENDV: print_str(s, "end of alignment template"); return;
    case CMD_CHAR_GIVEN: print_esc_lit(s, "char"); print_hex(s, chr); return;
    case CMD_MATH_GIVEN: print_esc_lit(s, "mathchar"); print_hex(s, chr); return;
    case CMD_XETEX_MATH_GIVEN:
        print_esc_lit(s, "Umathchar");
        print_hex(s, XMATH_CLASS(chr));
        print_hex(s, XMATH_FAM(chr));
        print_hex(s, XMATH_CHAR(chr));
        return;
    default: break;
    }
    if (cmd == CMD_IF_TEST && chr >= 32) {
        print_esc_lit(s, "unless");
        chr -= 32;
    }
    if (cmd == CMD_END_TEMPLATE) { print_esc_lit(s, "outer endtemplate"); return; }
    if (cmd >= CMD_CALL) {
        int n = cmd - CMD_CALL;
        const TokList *list = toktab_get(s, (uint32_t)chr);
        if (list->length && list->tokens[0] == TOK_SPECIAL(SPEC_PROTECTED, 0)) n += 4;
        if (n & 4) print_esc_lit(s, "protected");
        if (n & 1) print_esc_lit(s, "long");
        if (n & 2) print_esc_lit(s, "outer");
        if (n > 0) print_char(s, ' ');
        print_str(s, "macro");
        return;
    }
    if (cmd >= CMD_ASSIGN_INT && cmd <= CMD_ASSIGN_TOKS) {
        Cell cell = (Cell)chr;
        const char *name = NULL;
        switch (CELL_REGION(cell)) {
        case REGION_COUNT: name = "count"; break;
        case REGION_DIMENREG: name = "dimen"; break;
        case REGION_SKIP: name = "skip"; break;
        case REGION_MUSKIP: name = "muskip"; break;
        case REGION_TOKSREG: name = "toks"; break;
        default: break;
        }
        if (name) { print_esc_lit(s, name); print_int(s, (long)CELL_INDEX(cell)); return; }
    }
    if (cmd == CMD_SET_FONT) { print_str(s, "select font "); print_font_name(s, chr); return; }
    const char *name = prim_name_in(s, cmd, chr);
    if (name) { print_esc_lit(s, name); return; }
    if (cmd == CMD_RELAX) { print_esc_lit(s, "relax"); return; }
    if (cmd == CMD_PAR_END) { print_esc_lit(s, "par"); return; }
    print_str(s, "[unknown command code!]");
}

void print_meaning(TexState *s) {
    print_cmd_chr(s, s->cur_cmd, s->cur_chr);
    if (s->cur_cmd >= CMD_CALL) {
        print_char(s, ':');
        print_ln(s);
        token_show(s, toktab_get(s, (uint32_t)s->cur_chr));
    } else if (s->cur_cmd == CMD_TOP_BOT_MARK && s->cur_chr < 5) {      /* e-TeX's \topmarks ... print no colon and no text */
        print_char(s, ':');
        print_ln(s);
    }
}

void show_cur_cmd_chr(TexState *s) {
    bool old = begin_diagnostic(s);
    print_nl(s, "{");
    /* TeX's shown_mode survives from one command to the next, so it is a cell */
    if (cell_get(s, CELL(REGION_PSEUDO, PS_SHOWN_MODE)) != s->mode) {
        print_mode(s, s->mode); print_str(s, ": "); cell_set(s, CELL(REGION_PSEUDO, PS_SHOWN_MODE), s->mode, true);
    }
    print_cmd_chr(s, s->cur_cmd, s->cur_chr);
    if (cell_get(s, CELL(REGION_INT, INT_TRACINGIFS)) > 0 && s->cur_cmd >= CMD_IF_TEST && s->cur_cmd <= CMD_FI_OR_ELSE) {
        print_str(s, ": ");
        rec_note_cond_read(s, true);           /* (the level counts the conditionals open where the unit began: record.c, 5.49) */
        long n, l;
        if (s->cur_cmd == CMD_FI_OR_ELSE) {
            print_cmd_chr(s, CMD_IF_TEST, s->cur_if);
            print_char(s, ' ');
            n = 0;
            l = s->if_line;
        } else {
            n = 1;
            l = current_line(s);
        }
        n += (long)s->cond_length;
        print_str(s, "(level ");
        print_int(s, n);
        print_char(s, ')');
        if (l != 0) { s->unit_uses_line = true; print_str(s, " entered on line "); print_int(s, l); }
    }
    print_char(s, '}');
    end_diagnostic(s, false, old);
}

/* Does `name` still name a primitive, and with which meaning? (\ifpdfprimitive, \pdfprimitive) */
bool prim_original(const TexState *s, const char *name, int *cmd, long *chr) {
    for (size_t i = 0; i < COUNT(prims); ++i)
        if (!strcmp(prims[i].name, name) && prim_enabled(s, prims[i].set, prims[i].name)) { *cmd = prims[i].cmd; *chr = prims[i].chr; return true; }
    {
#define P_INT(id, nm, def, set) if (!strcmp(nm, name) && prim_enabled(s, set, nm)) { *cmd = CMD_ASSIGN_INT; *chr = CELL(REGION_INT, INT_##id); return true; }
#define P_DIMEN(id, nm, def, set) if (!strcmp(nm, name) && prim_enabled(s, set, nm)) { *cmd = CMD_ASSIGN_DIMEN; *chr = CELL(REGION_DIMEN, DIMEN_##id); return true; }
#define P_GLUE(id, nm, def, set) if (!strcmp(nm, name) && prim_enabled(s, set, nm)) { *cmd = CMD_ASSIGN_GLUE; *chr = CELL(REGION_GLUE, GLUE_##id); return true; }
#define P_MUGLUE(id, nm, def, set) if (!strcmp(nm, name) && prim_enabled(s, set, nm)) { *cmd = CMD_ASSIGN_MU_GLUE; *chr = CELL(REGION_MUGLUE, MUGLUE_##id); return true; }
#define P_TOKS(id, nm, def, set) if (!strcmp(nm, name) && prim_enabled(s, set, nm)) { *cmd = CMD_ASSIGN_TOKS; *chr = CELL(REGION_TOKS, TOKS_##id); return true; }
        INT_PARAMS(P_INT)
        DIMEN_PARAMS(P_DIMEN)
        GLUE_PARAMS(P_GLUE)
        MUGLUE_PARAMS(P_MUGLUE)
        TOKS_PARAMS(P_TOKS)
    }
    return false;
}

/* Every primitive name with whether it is implemented, for the census table. */
void prims_list(void (*callback)(void *, const char *, bool, int), void *context) {
    for (size_t i = 0; i < COUNT(prims); ++i) callback(context, prims[i].name, true, prims[i].set);
#define L_INT(id, nm, def, set) callback(context, nm, true, set);
    INT_PARAMS(L_INT) DIMEN_PARAMS(L_INT) GLUE_PARAMS(L_INT) MUGLUE_PARAMS(L_INT) TOKS_PARAMS(L_INT)
    for (size_t i = 0; i < COUNT(unimplemented_etex); ++i) callback(context, unimplemented_etex[i], false, SET_ETEX);
    for (size_t i = 0; i < COUNT(unimplemented_pdf); ++i)
        if (unimplemented_pdf[i][strlen(unimplemented_pdf[i]) - 1] != '_') callback(context, unimplemented_pdf[i], false, SET_PDF);
}
