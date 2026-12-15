/* Internal interfaces of the TeX core. */
#ifndef NUTEX_TEX_H
#define NUTEX_TEX_H

#include "state.h"
#include "pdfout.h"
#include "utf8.h"

#include <string.h>

#define INFINITY_INT 2147483647L
#define MAX_DIMEN 1073741823L
#define UNITY 65536L
#define NO_EXPAND_FLAG 257
#define DRAFT_MARK_FLAG 258     /* the chr of the \relax that get_x_token hands main_control for an undefined control sequence in draft mode */
#define VMODE_ID 1
#define HMODE_ID 2
#define MMODE_ID 3

/* convert-style primitives (CMD_CONVERT operands) */
enum {
    CONV_NUMBER, CONV_ROMAN, CONV_STRING, CONV_MEANING, CONV_FONTNAME, CONV_JOBNAME,
    CONV_ETEXREVISION, CONV_PDFTEXREVISION, CONV_PDFTEXBANNER, CONV_PDFSTRCMP, CONV_PDFESCAPESTRING,
    CONV_PDFESCAPENAME, CONV_PDFESCAPEHEX, CONV_PDFUNESCAPEHEX, CONV_PDFMDFIVESUM, CONV_PDFFILESIZE,
    CONV_PDFFILEMODDATE, CONV_PDFFILEDUMP, CONV_PDFCREATIONDATE, CONV_PDFUNIFORMDEVIATE,
    CONV_PDFNORMALDEVIATE, CONV_EXPANDED, CONV_PDFPRIMITIVE, CONV_PDFCOLORSTACKINIT, CONV_PDFPAGEREF, CONV_PDFMATCH, CONV_PDFLASTMATCH, CONV_PDFFONTSIZE, CONV_LEFTMARGINKERN, CONV_RIGHTMARGINKERN,
    /* XeTeX's (xetex.c) */
    CONV_XETEXREVISION, CONV_UCHAR, CONV_UCHARCAT, CONV_XETEXVARIATIONNAME, CONV_XETEXFEATURENAME, CONV_XETEXSELECTORNAME,
    CONV_XETEXGLYPHNAME
};

/* CMD_LAST_ITEM operands */
enum {
    LI_LASTPENALTY, LI_LASTKERN, LI_LASTSKIP, LI_INPUTLINENO, LI_BADNESS,
    LI_ETEXVERSION, LI_CURRENTGROUPLEVEL, LI_CURRENTGROUPTYPE, LI_CURRENTIFLEVEL, LI_CURRENTIFTYPE,
    LI_CURRENTIFBRANCH, LI_FONTCHARWD, LI_FONTCHARHT, LI_FONTCHARDP, LI_FONTCHARIC,
    LI_PARSHAPELENGTH, LI_PARSHAPEINDENT, LI_PARSHAPEDIMEN, LI_NUMEXPR, LI_DIMEXPR, LI_GLUEEXPR,
    LI_MUEXPR, LI_GLUESTRETCHORDER, LI_GLUESHRINKORDER, LI_GLUESTRETCH, LI_GLUESHRINK,
    LI_MUTOGLUE, LI_GLUETOMU, LI_LASTNODETYPE, LI_PDFTEXVERSION, LI_PDFSHELLESCAPE,
    LI_PDFRANDOMSEED, LI_PDFELAPSEDTIME, LI_PDFLASTOBJ, LI_PDFLASTXFORM, LI_PDFLASTXIMAGE,
    LI_PDFLASTXIMAGEPAGES, LI_PDFLASTANNOT, LI_PDFLASTXPOS, LI_PDFLASTYPOS, LI_PDFLASTLINK,
    LI_PDFLASTXIMAGECOLORDEPTH, LI_PDFRETVAL,
    /* XeTeX's (xetex.c): the version, then the queries of a font (font.c and the OpenType code of 5.92) */
    LI_XETEXVERSION, LI_XETEXCOUNTGLYPHS, LI_XETEXCOUNTVARIATIONS, LI_XETEXVARIATION, LI_XETEXFINDVARIATIONBYNAME,
    LI_XETEXVARIATIONMIN, LI_XETEXVARIATIONMAX, LI_XETEXVARIATIONDEFAULT, LI_XETEXCOUNTFEATURES, LI_XETEXFEATURECODE,
    LI_XETEXFINDFEATUREBYNAME, LI_XETEXISEXCLUSIVEFEATURE, LI_XETEXCOUNTSELECTORS, LI_XETEXSELECTORCODE,
    LI_XETEXFINDSELECTORBYNAME, LI_XETEXISDEFAULTSELECTOR, LI_XETEXOTCOUNTSCRIPTS, LI_XETEXOTCOUNTLANGUAGES,
    LI_XETEXOTCOUNTFEATURES, LI_XETEXOTSCRIPTTAG, LI_XETEXOTLANGUAGETAG, LI_XETEXOTFEATURETAG, LI_XETEXCHARGLYPH,
    LI_XETEXGLYPHINDEX, LI_XETEXGLYPHBOUNDS, LI_XETEXFONTTYPE, LI_XETEXFIRSTFONTCHAR, LI_XETEXLASTFONTCHAR,
    LI_XETEXPDFPAGECOUNT
};

/* CMD_SHOW operands */
enum { SHOW_CODE, SHOW_BOX_CODE, SHOW_THE_CODE, SHOW_LISTS_CODE, SHOW_GROUPS, SHOW_TOKENS, SHOW_IFS };

/* CMD_IF_TEST operands (TeX's numbering, then e-TeX and pdfTeX) */
enum {
    IF_CHAR_CODE, IF_CAT_CODE, IF_INT_CODE, IF_DIM_CODE, IF_ODD_CODE, IF_VMODE_CODE, IF_HMODE_CODE,
    IF_MMODE_CODE, IF_INNER_CODE, IF_VOID_CODE, IF_HBOX_CODE, IF_VBOX_CODE, IFX_CODE, IF_EOF_CODE,
    IF_TRUE_CODE, IF_FALSE_CODE, IF_CASE_CODE, IF_DEF_CODE, IF_CS_CODE, IF_FONT_CHAR_CODE,
    IF_IN_CSNAME_CODE, IF_PDFPRIMITIVE_CODE, IF_PDFABSNUM_CODE, IF_PDFABSDIM_CODE
};

/* Unicode documents (docs/tex-core-roadmap.md 5.92): a math code in XeTeX's form, family << 24 | class << 21 | character (32 bits; \Umathcodenum
 * shows it as a signed number), with XMATH_ACTIVE for "8000. A MATHCODE cell holds that form exclusive-or the character, so that the
 * default of every character (itself, class 0, family 0) is a zero cell. */
#define XMATH_ACTIVE 0x1FFFFFL
#define XMATH_CHAR(v) ((long)(v) & 0x1FFFFFL)
#define XMATH_CLASS(v) (((long)(v) >> 21) & 7L)
#define XMATH_FAM(v) (((long)(v) >> 24) & 0xFFL)
#define XMATH_MAKE(cls, fam, chr) ((((long)(fam) & 0xFFL) << 24) | (((long)(cls) & 7L) << 21) | ((long)(chr) & 0x1FFFFFL))
static inline long math_code_from_tex(long n) {
    if (n == 0x8000) {
        return XMATH_ACTIVE;
    }
    return XMATH_MAKE(n / 0x1000, (n / 0x100) % 16, n % 0x100);
}
static inline Value math_code_store(long c, long code) {
    return (Value)(code ^ c);
}
static inline long math_code_load(long c, Value stored) {
    return (long)stored ^ c;
}
/* The XeTeX form as TeX's 15-bit code ("8000 for an active character), or -1 when it does not fit (a character beyond 255, a
 * family beyond 15). */
static inline long math_code_to_tex(long code) {
    if (code == XMATH_ACTIVE) {
        return 0x8000;
    }
    if (XMATH_CHAR(code) > 255 || XMATH_FAM(code) > 15) {
        return -1;
    }
    return XMATH_CLASS(code) * 0x1000 + XMATH_FAM(code) * 0x100 + XMATH_CHAR(code);
}
/* Unicode documents (xetex.c): the operands of CMD_XETEX_CODE and CMD_XETEX_EXT, and what they do. */
enum { XC_UMATHCODE, XC_UMATHCODENUM, XC_UDELCODE, XC_UDELCODENUM, XC_CHARCLASS, XC_INTERCHARTOKS };
enum { XE_INPUTENCODING, XE_DEFAULTENCODING, XE_LINEBREAKLOCALE, XE_GLYPH, XE_PICFILE, XE_PDFFILE };
#define CHAR_CLASS_MAX 4095     /* XeTeX's classes are 0..4095, 4095 the boundary of a text */
#define CHAR_CLASS_IGNORED 4096 /* a character of this class is passed over by \XeTeXinterchartoks (combining marks) */
void xetex_assign(TexState *s, bool global);                       /* CMD_XETEX_CODE in prefixed_command */
void xetex_scan_code(TexState *s, long code, int level);                    /* CMD_XETEX_CODE as an internal quantity: cur_val */
void xetex_extension(TexState *s);                                 /* CMD_XETEX_EXT in main_control */
bool xetex_convert(TexState *s, int code);                         /* \XeTeXrevision, \Uchar, \Ucharcat: true when done */
/* \XeTeXinterchartoks (XeTeX's check_for_inter_char_toks and check_for_post_char_toks): the state of a run of characters is the
 * class of the one before (`prev_class`, CHAR_CLASS_MAX at the start of the run) and of the last one (`space_class`). True when tokens
 * were inserted: the character (or the token after the run) is put back after them, and the run ends. */
bool xetex_interchar_char(TexState *s, long *prev_class, long *space_class);
bool xetex_interchar_post(TexState *s, long *prev_class, long space_class);
void xetex_last_item(TexState *s, int code);                       /* the queries of a font: \XeTeXcountglyphs .. \XeTeXglyphbounds */
long scan_math_fam(TexState *s);                                   /* XeTeX's scan_math_fam_int: a family 0..255 */
long scan_math_class(TexState *s);                                 /* XeTeX's scan_math_class_int: a class 0..7 */
long scan_usv(TexState *s);                                        /* XeTeX's scan_usv_num: a character 0..0x10FFFF */
long xetex_math_char(TexState *s, bool one_number);                /* \\Umathchar(def), or \\Umathcharnum(def) with one_number */
void int_error(TexState *s, long n);                               /* " (n)" and the end of an error message */
/* XeTeX's \Udelcode form: bit 30 set, family << 21 | character (docs/tex-core-roadmap.md 5.92) */
#define XDEL_FLAG 0x40000000L
/* The largest character code: 255, or 0x10FFFF in a Unicode document. */
static inline long max_char_code(const TexState *s) {
    if (s->unicode) {
        return 0x10FFFFL;
    }
    return 255;
}

/* record.c: hooks called from the interpreter (no-ops when not recording) */
void rec_note_pop(TexState *s, size_t index);       /* save stack entry `index` is about to be popped */
void rec_note_save_read_all(TexState *s);           /* the whole save stack is about to be read */
typedef enum { POP_RESTORED, POP_RETAINED, POP_BOUNDARY } SavePop;
/* The named destinations referred to and never made, as the end of a job reports them (pdfout.c); the whole report of the end of a
 * job (the destinations, the warnings about font attributes and the list of font files, pdfout.c), and the recorder's note of the
 * report a unit printed: the replay of the final unit compares it with the report of this build (record.c). */
void pdf_missing_dest_names(TexState *s, StrBuf *out);
void pdf_end_report(TexState *s, StrBuf *out);
void rec_note_dest_report(TexState *s, const uint8_t *names, size_t length);
void rec_note_pop_entry(TexState *s, size_t index, Cell cell, SavePop how);   /* save entry `index` was popped (record.c) */
void rec_note_kind_read(TexState *s, Cell cell);    /* a meaning was looked at only for whether it is \outer or & or \cr (record.c) */
void rec_note_skip_read(TexState *s, Cell cell);    /* ... in skipped text: whether it is also a conditional or \fi, \else, \or (record.c) */
void rec_note_file_size_read(TexState *s, Cell cell);   /* a disk file's content cell read for its length alone (record.c, 5.60) */
void rec_file_opened(TexState *s, Cell cell);   /* \input opened the disk file of this content cell (record.c, 5.60) */
void rec_file_consumed(TexState *s);    /* the next token is taken after rec_file_opened: the bytes are read (record.c, 5.60) */
/* e-TeX's test of a local assignment against the value the cell has (record.c, rec_assign_test) */
typedef enum { ASSIGN_TEST_READ, ASSIGN_TEST_SET, ASSIGN_TEST_SAME } AssignTest;
AssignTest rec_assign_test(TexState *s, Cell cell, Value value);
bool rec_name_fetch_free(const TexState *s);       /* the meaning of the name get_r_token fetches is not an input (record.c) */
/* The operands of a comparison (\ifnum, \ifdim, \ifodd) and their sources, from rec_cmp_begin to rec_cmp_end (record.c, roadmap 5.38). */
typedef struct { bool active; uint64_t serial; int errors, history; long value[2]; CmpSrc src[2]; } CmpTrace;
/* The digits of one decimal number as scan_int reads them, against the digits of the last macro of digits called (TexState.cmp). */
typedef struct { uint32_t count, serial; bool bad; } CmpDigits;
void rec_cmp_begin(TexState *s, CmpTrace *t);
void rec_cmp_operand(TexState *s, CmpTrace *t, int k, long value);
void rec_cmp_end(TexState *s, CmpTrace *t, int nops, char test, bool absolute, bool outcome);
Value rec_cmp_read(TexState *s, Cell cell, uint32_t *pos, bool unread);
void rec_cmp_meaning(TexState *s, Cell cell, uint32_t pos);
bool rec_cmp_fresh(const TexState *s);
void rec_cmp_macro(TexState *s, const TokList *macro, size_t first, bool fresh);
long rec_cmp_digit_at_top(const TexState *s);
void rec_cmp_backed_up(TexState *s, long digit);
void rec_cmp_digit(TexState *s, CmpDigits *d);
CmpSrc rec_cmp_digits_src(const TexState *s, const CmpDigits *d);
/* A parameterless macro whose body one call reads whole while it matches its parameters, `\expandafter C M` (rec_proj.c, roadmap 5.51):
 * \expandafter notes where the read of M's meaning is (rec_proj_mark before the token is read, rec_proj_read after), and once M is
 * expanded and C's token put back, the candidate (rec_proj_candidate). C's macro_call says when it begins to match (rec_proj_call),
 * hands over every token it reads while TexState.proj.logging is set (rec_proj_log) and says how the call ended (rec_proj_matched).
 * \ifx asks which watched argument the token just read is (rec_proj_ifx_param) and reports its outcome (rec_proj_ifx). */
size_t rec_proj_mark(const TexState *s);
uint32_t rec_proj_read(TexState *s, size_t mark);
void rec_proj_candidate(TexState *s, uint32_t pos, NameId cs, Token back);
void rec_proj_call(TexState *s, const TokList *macro, size_t r0);
void rec_proj_log(TexState *s, const Token *tokens, size_t n);
void rec_proj_matched(TexState *s, bool ok);
int rec_proj_ifx_param(const TexState *s);
void rec_proj_ifx(TexState *s, int from_first, int from_second, Token first, int first_cmd, long first_chr, Token second, int second_cmd,
                  long second_chr, bool outcome, bool by_marks);
/* expand.c: TeX's matching of a macro's parameters (macro_call) run on an array of tokens instead of the input (roadmap 5.51). `L` is
 * the parameter text from its first match or delimiter token to its end_match; the arguments are appended to `args`, `spans` (room for
 * PROJ_PARAMS) says where each one is. True when the match ends without an error exactly at the end of the n tokens of `input`. */
typedef struct { Token *data; size_t length, capacity; } MatchBuf;
typedef struct { size_t start, length; } MatchSpan;
bool macro_match_tokens(const Token *L, bool is_long, Token par_token, const Token *input, size_t n, MatchBuf *args, MatchSpan *spans,
                        int *count);
/* expand.c: \ifx of two tokens read as (cmd, chr): `decided` is false when the outcome needs the digits of line marks (5.27) */
bool ifx_same_plain(int first_cmd, long first_chr, int second_cmd, long second_chr, bool *decided);
bool rec_fault_page_keep(void);                     /* NUTEX_FAULT=pagekeep: the page builder uses the page it kept without looking at the cell */
bool rec_fault_dest_seen(void);                     /* NUTEX_FAULT=destseen: the shipped destinations are looked at untracked */
void rec_count_holders(TexState *s, uint32_t *seen);   /* toktab_check: the holders the recorder owns */
bool rec_checkpoint(TexState *s);
bool rec_loop_checkpoint(TexState *s);              /* rec_build.c: a checkpoint inside a token-list loop (5.93) */
void rec_loop_context(TexState *s);                 /* print.c: show_context ran (a unit that began on a loop stack saw its read parts) */
void rec_free_replaced(TexState *s);              /* frees the units kept builds replaced (rec_build.c, 5.64) */
/* mouth.c: a line read ahead may be read again (a line of the file the unit began in, or of the file a unit that left its own goes on
 * in, 5.57, 5.74); it was: the unit looked at file f up to ahead_end (the bytes that made token t), the line from line_start is read
 * again (rec_build.c) */
bool rec_read_ahead_allowed(const TexState *s);
void rec_read_ahead(TexState *s, const InputLevel *f, size_t ahead_end, size_t line_start, Token t);
void rec_line_shown(TexState *s, const InputLevel *f);  /* print.c: the context of an error showed the line in f's buffer (5.74) */
void run_output_routine(TexState *s);               /* exec.c: runs main_control until the output routine that is active has ended */
void rec_poll(TexState *s);                          /* may abandon the build (a time limit, or a new request on stdin): does not return then */
/* A shell command (shell.c) is about to run: the session writer is waited for, and the answer says whether the command is to be watched,
 * and what stops it then (rec_poll's time limit, and stdin); a command stopped
 * abandons the build as rec_poll does (does not return); one that ran, and one whose earlier run was taken, for the statistics */
bool rec_shell_watch(TexState *s, double *deadline_ms, bool *input);
void rec_shell_interrupted(TexState *s) __attribute__((noreturn));
void rec_shell_ran(TexState *s, double ms);
void rec_shell_reused(TexState *s);
void shell_memo_free(TexState *s);
bool rec_script_mode(TexState *s);                   /* M9: appends to the outer list go to the unit's script (record.c) */
void rec_g_enter(TexState *s);                       /* the page builder is about to run: the page phase of the unit begins */
/* Box records (roadmap 5.41). begin_box asks before it opens the box's list whether a record of the box from the last build applies
 * (it then sets cur_box and returns true: the box is not executed); package says when the box's list has been packaged. */
bool rec_box_begin(TexState *s, int group, long spec_code, long dimen);
void rec_box_end(TexState *s, bool adjusted);
/* the conditional stack was looked at (a box that does keeps no record); `unit`: a conditional open where the unit began (record.c, 5.49) */
void rec_note_cond_read(TexState *s, bool unit);
void rec_box_level_popped(TexState *s);              /* mouth.c: a level the box being recorded found there is about to be popped */
void rec_g_leave(TexState *s);                       /* the page builder (and the output routine it started) is done */
void outer_append_nodes(TexState *s, Node *const *nodes, size_t count);   /* build.c: onto the contribution list cell; retains */
void outer_script_flush(TexState *s);                /* build.c: hand the script to the cell (a write by the running phase) */                   /* main loop at a possible checkpoint; true = job finished by replay */

/* box contexts (TeX's box_flag and friends, with e-TeX's 32768 registers) and \\box-like command codes */
#define BOX_FLAG 0x40000000L
#define GLOBAL_BOX_FLAG (BOX_FLAG + 32768)
#define SHIP_OUT_FLAG (BOX_FLAG + 65536)
#define LEADER_FLAG (SHIP_OUT_FLAG + 1)
enum { BC_BOX, BC_COPY, BC_LASTBOX, BC_VSPLIT, BC_VTOP, BC_VBOX, BC_HBOX };
enum { EXACTLY = 0, ADDITIONAL = 1 };
/* glue commands */
enum { FIL_CODE, FILL_CODE, SS_CODE, FIL_NEG_CODE, SKIP_CODE, MSKIP_CODE };

/* print.c */
void print_char(TexState *s, int c);            /* TeX's print_char: honours \newlinechar */
void print_str(TexState *s, const char *text);  /* literal text, one print_char per byte */
void print_ln(TexState *s);
void print_nl(TexState *s, const char *text);
void print_end_statistics_line(TexState *s);
void print_nl_after_statistics(TexState *s, const char *text);  /* print_nl of the message after the statistics (print.c) */
void print_gap(TexState *s, long limit, bool term_counts);   /* a new line or a space before a name or a number (print.c) */
void print_int(TexState *s, long value);
void print_code(TexState *s, int c);            /* TeX's print(c) for a character code */
void print_esc(TexState *s, const uint8_t *text, size_t length);
void print_esc_lit(TexState *s, const char *text);
void print_file_name(TexState *s, const char *text);   /* quotes a name that contains a space */
void print_cs(TexState *s, NameId id);
void print_cs_plain(TexState *s, NameId id);    /* sprint_cs: no trailing space */
void print_scaled(TexState *s, long value);
void print_hex(TexState *s, long value);
void print_roman_int(TexState *s, long value);
void print_spec(TexState *s, GlueSpec g, const char *unit);
void print_glue(TexState *s, long d, int order, const char *unit);
void show_token_list(TexState *s, const Token *tokens, size_t length, long limit);
void token_show(TexState *s, const TokList *list);
void show_context(TexState *s);
bool begin_diagnostic(TexState *s);
/* TeX's history (print.c, history_at_least), with its error_message_issued split in two so that draft mode (draft.c) can tell the
 * errors it draws from the others. It only ever rises; a build fails as TeX's job does on any error, except under --draft, where only
 * a history of HISTORY_ERROR or more fails it (rec_build.c, build_failed). */
enum {
    HISTORY_SPOTLESS = 0,
    HISTORY_WARNING = 1,            /* warning_issued */
    HISTORY_MESSAGE = 2,            /* error_message_issued by \show's report (not counted as an error in scroll mode) or by an undefined
                                       control sequence, the error draft mode draws in red */
    HISTORY_ERROR = 3,              /* error_message_issued by any other error */
    HISTORY_FATAL = 4,              /* fatal_error_stop */
};
void history_at_least(TexState *s, int value);
/* Whether the job, as far as it has run, may still be committed when it ends: no error under --draft but undefined control sequences
 * (and \show's reports), none at all without it. A fatal error or an interruption later can still make it fail. */
bool job_may_commit(const TexState *s);
void end_diagnostic(TexState *s, bool blank_line, bool old);
TokBuf *tb_new(TexState *s);                    /* pooled scratch buffers, freed by state_free on any exit */
void tb_free(TexState *s, TokBuf *buffer);
StrBuf *sb_new(TexState *s);
void sb_free(TexState *s, StrBuf *buffer);

/* errors: always finish the current line, add a blank line, and continue (scroll mode) */
void print_err(TexState *s, const char *text);
void error_end(TexState *s);
void error_end_undefined(TexState *s);                          /* error_end for an undefined control sequence (HISTORY_MESSAGE) */
void error_end_fatal(TexState *s);
void error_end_help(TexState *s, const TokList *help);
void census_note(TexState *s, const char *what);
void census_report(TexState *s);                    /* TeX's error(): after print_err and any extra text */
void tex_error(TexState *s, const char *format, ...);
void tex_fatal(TexState *s, const char *format, ...);
/* Roadmap rule 6: an explicit error naming the feature, then stop the job. */
void tex_unsupported(TexState *s, const char *format, ...);
/* A file of the TeX tree that cannot be fetched (`why` names the file, the package and the cause): an error, then stop the job. */
void tex_fetch_failed(TexState *s, const char *why);

/* prims.c */
void primitives_init(TexState *s);
void print_cmd_chr(TexState *s, int cmd, long chr);
void print_meaning(TexState *s);
void show_cur_cmd_chr(TexState *s);
void print_mode(TexState *s, int mode);
const char *prim_name(int cmd, long chr);
void prims_list(void (*callback)(void *, const char *, bool, int), void *context);
bool prim_original(const TexState *s, const char *name, int *cmd, long *chr);
bool primitive_name_meaning(const TexState *s, NameId id, int *cmd, long *chr);

/* mouth.c */
void mouth_open_file(TexState *s, const char *name, const uint8_t *data, size_t length, uint8_t *storage);
void mouth_open_file_at(TexState *s, const char *name, const uint8_t *data, size_t length, uint8_t *storage,
                        size_t position, long line_number);
void get_next(TexState *s);
void get_token(TexState *s);
void get_x_token(TexState *s);
void x_token(TexState *s);
void back_input(TexState *s);
void back_input_unexpanded(TexState *s);
enum { TAKE_NO_BRACES = 1, TAKE_NO_MAC_PARAM = 2, TAKE_NO_EXPANDABLE = 4, TAKE_NO_MEMORY_CHECK = 8, TAKE_NO_CS = 16, TAKE_THROUGH_CLOSE = 32 };
#define TAKE_NO_TOKEN 0xFFFFFFFFu       /* no token has this value: every bit of a control sequence's number set */
void mouth_skip_plain(TexState *s);
void back_error(TexState *s, const char *format, ...);
void back_error_end(TexState *s);                                 /* back_input, then error_end */
void ins_error_end(TexState *s);
void begin_token_list(TexState *s, TokList *list, int token_type);
void end_token_list(TexState *s);
void back_list(TexState *s, TokList *list);                       /* backed_up */
void ins_list(TexState *s, TokList *list);                        /* inserted */
void pop_finished_levels(TexState *s);
void mouth_pop_file(TexState *s);
void mouth_pop_level(TexState *s);
void mouth_push_copy(TexState *s, int token_type, TokList *list, const Token *one, size_t count, size_t index, NameId macro_name,
                     int param_count, const size_t *arg_lengths, const Token *args);
bool split_line(const uint8_t *data, size_t length, size_t *position, size_t *line_start, size_t *line_length);
void mouth_push_line(TexState *s, const uint8_t *bytes, size_t n, int name_code);
void mouth_push_pseudo(TexState *s, uint8_t *data, size_t *lens, size_t count, int name_code);
long current_line(TexState *s);
long current_line_raw(TexState *s);
bool current_line_is_old(const TexState *s);
bool mouth_boundary(TexState *s);
/* Whether the nest is one rec_checkpoint can take a checkpoint in: the outer vertical list, or the outer paragraph. Elsewhere (a box,
 * the output routine, an alignment) mouth_boundary is not asked: the used-up levels it pops are popped by the next get_next, as TeX
 * pops them, and the rest of the line it passes over is passed over there. */
static inline bool mouth_boundary_possible(const TexState *s) {
    if (s->nest_len == 1) {
        return true;
    }
    return s->nest_len == 2 && s->mode == HMODE_ID;
}
void check_outer_validity(TexState *s);
void runaway(TexState *s);
void overflow(TexState *s, const char *what, long n);

/* scan.c */
long scan_int(TexState *s);
long scan_char_num(TexState *s);
long scan_register_num(TexState *s);
long scan_four_bit_int(TexState *s);
long scan_fifteen_bit_int(TexState *s);
long scan_twenty_seven_bit_int(TexState *s);
long scan_eight_bit_int(TexState *s);
void scan_optional_equals(TexState *s);
void scan_left_brace(TexState *s);
bool scan_keyword(TexState *s, const char *keyword);
void scan_dimen(TexState *s, bool mu, bool inf, bool shortcut);
void scan_normal_dimen(TexState *s);
void scan_glue(TexState *s, int level);
void scan_something_internal(TexState *s, int level, bool negative);
void scan_font_ident(TexState *s);
void scan_general_text(TexState *s, TokBuf *out);                 /* e-TeX: {balanced text}, unexpanded */
TokList *scan_toks(TexState *s, bool macro_def, bool xpand);
void define_meaning(TexState *s, NameId id, int cmd, long chr, bool global);
void cell_assign_ex(TexState *s, Cell cell, Value value, bool global, bool fresh);
void mu_error(TexState *s);
void get_x_or_protected(TexState *s);
long x_over_n(TexState *s, long x, long n, long *remainder);
long xn_over_d(long x, long n, long d, long *remainder);
long nx_plus_y(TexState *s, long n, long x, long y);
long mult_and_add(TexState *s, long n, long x, long y, long max_answer);
GlueSpec glue_zero(void);
GlueSpec glue_get(TexState *s, long index);
long glue_new(TexState *s, GlueSpec g);
void scan_last_item(TexState *s, int code, int level);
void scan_normal_glue(TexState *s);
void scan_mu_glue(TexState *s);
void scan_expr(TexState *s, int code);
void tok_memory_check(TexState *s, size_t buffered);
/* tokbuf_push plus the main-memory limit, checked every 65536 tokens */
static inline void tok_push(TexState *s, TokBuf *buf, Token t) {
    tokbuf_push(buf, t);
    if ((buf->length & 0xFFFF) == 0) {
        tok_memory_check(s, buf->length);
    }
}

/* An \outer macro, or the end of an alignment template (TeX's outer_call and above). */
static inline bool cmd_is_outer(int cmd) {
    return cmd == CMD_OUTER_CALL || cmd == CMD_LONG_OUTER_CALL || cmd == CMD_END_TEMPLATE;
}

/* A meaning that a scanner which only appends the token, or only matches it against a macro's parameter text, looks at for nothing
 * but its kind (record.c's kind reads, 5.45): not \outer (an error there), not a & or \cr (which could end an alignment entry), not a
 * macro parameter character (which a definition's body treats as one after a #). */
static inline bool cmd_kind_plain(int cmd) {
    if (cmd_is_outer(cmd)) {
        return false;
    }
    if (cmd >= CAT_TAB_MARK && cmd <= CAT_MAC_PARAM) {
        return false;
    }
    return true;
}

/* Whether get_next would hand this token of a token list over with no effect but the brace count, and what it is: a character that
 * is not a special marker, an alignment tab or a carriage return, or a control sequence whose meaning this piece has read
 * already and that is not \outer and does not mean an alignment tab or a carriage return. The token classes of the two loops
 * below. */
enum { PLAIN_NOT, PLAIN_OTHER, PLAIN_LEFT_BRACE, PLAIN_RIGHT_BRACE, PLAIN_MAC_PARAM, PLAIN_CS };

static inline __attribute__((always_inline)) int plain_class(const TexState *s, Token t, int *cmd) {
    if (TOK_IS_CS(t)) {
        Value meaning;
        if (!cell_get_noted(s, CELL(REGION_MEANING, TOK_CS_ID(t)), &meaning)) {
            return PLAIN_NOT;
        }
        *cmd = MEANING_CMD(meaning);
        if (cmd_is_outer(*cmd) || (*cmd >= CAT_TAB_MARK && *cmd <= CAT_CAR_RET)) {
            return PLAIN_NOT;
        }
        return PLAIN_CS;
    }
    int cat = TOK_CAT(t);
    *cmd = cat;
    if (cat == 0 || cat == CAT_TAB_MARK || cat == CAT_CAR_RET) {
        return PLAIN_NOT;
    }
    if (cat == CAT_LEFT_BRACE) {
        return PLAIN_LEFT_BRACE;
    }
    if (cat == CAT_RIGHT_BRACE) {
        return PLAIN_RIGHT_BRACE;
    }
    if (cat == CAT_MAC_PARAM) {
        return PLAIN_MAC_PARAM;
    }
    return PLAIN_OTHER;
}

/* What a run of "get_token; append the token to `buf`" does, for as many tokens of the current token list as are plain
 * (plain_class) and are wanted by the caller's loop; the scanners of macro arguments and of token lists spend their time here.
 * It stops, with the token unread, before: the end of the list or anything get_next has more to do for (the caller's next
 * get_token does it); `stop1` and `stop2` (pass TAKE_NO_TOKEN for none); the right brace that would bring *unbalance to zero
 * (with TAKE_THROUGH_CLOSE that brace is read as well, as get_next reads it, and not appended: *unbalance is then zero and
 * cur_tok and its companions are the brace's); any brace with TAKE_NO_BRACES; a macro parameter character (or a control sequence
 * that means one) with TAKE_NO_MAC_PARAM; a control sequence that get_x_token would expand (or that is undefined) with TAKE_NO_EXPANDABLE; any
 * control sequence with TAKE_NO_CS. TAKE_NO_MEMORY_CHECK is for a caller that appends with tokbuf_push, without tok_push's look
 * at the main-memory limit. Braces taken are counted in *unbalance and in align_state as get_next counts them. Otherwise cur_tok
 * and its companions are not set: the caller reads its next token before it looks at them. Returns how many tokens were taken.
 * No read is noted, because only control sequences whose read is noted already are taken. Inline, because the callers pass
 * constant flags and most calls take a handful of tokens. */
static inline __attribute__((always_inline)) size_t mouth_take_plain(TexState *s, TokBuf *buf, long *unbalance, Token stop1,
                                                                    Token stop2, int flags) {
    InputLevel *level = s->input_top;       /* (no tokens when the stack is empty or a file is being read) */
    const Token *tokens = level->tokens;
    size_t first = level->index;
    size_t index = first;
    size_t count = level->count;
    long depth = *unbalance;
    bool closed = false;
    while (index < count) {
        Token t = tokens[index];
        if (t == stop1 || t == stop2) {
            break;
        }
        int cmd = 0;
        int class = plain_class(s, t, &cmd);
        if (class == PLAIN_NOT) {
            break;
        }
        if (class == PLAIN_CS) {
            if (flags & TAKE_NO_CS) {
                break;
            }
            if ((flags & TAKE_NO_EXPANDABLE) && IS_EXPANDABLE(cmd)) {
                break;
            }
            if ((flags & TAKE_NO_MAC_PARAM) && cmd == CAT_MAC_PARAM) {
                break;
            }
        } else if (class == PLAIN_LEFT_BRACE) {
            if (flags & TAKE_NO_BRACES) {
                break;
            }
            depth += 1;
        } else if (class == PLAIN_RIGHT_BRACE) {
            if (flags & TAKE_NO_BRACES) {
                break;
            }
            if (depth == 1) {
                if (flags & TAKE_THROUGH_CLOSE) {
                    closed = true;
                }
                break;
            }
            depth -= 1;
        } else if (class == PLAIN_MAC_PARAM) {
            if (flags & TAKE_NO_MAC_PARAM) {
                break;
            }
        }
        index += 1;
    }
    size_t taken = index - first;
    if (closed) {
        /* the closing brace is read as get_next reads it, and not appended */
        Token brace = tokens[index];
        index += 1;
        depth = 0;
        s->poll_count -= 1;
        s->cur_cs = NAME_NONE;
        s->cur_cmd = CAT_RIGHT_BRACE;
        s->cur_chr = (long)TOK_CODE(brace);
        s->cur_tok = brace;
    }
    if (taken == 0) {
        level->index = index;
        s->align_state += depth - *unbalance;
        *unbalance = depth;
        return 0;
    }
    size_t old_length = buf->length;
    size_t new_length = old_length + taken;
    while (buf->capacity < new_length) {
        tokbuf_grow(buf);
    }
    memcpy(buf->data + old_length, tokens + first, taken * sizeof *tokens);
    buf->length = new_length;
    if ((new_length >> 16) != (old_length >> 16) && !(flags & TAKE_NO_MEMORY_CHECK)) {
        tok_memory_check(s, new_length);        /* the main-memory limit, where the caller's loop appends with tok_push */
    }
    level->index = index;
    s->align_state += depth - *unbalance;
    *unbalance = depth;
    s->poll_count -= (int)taken;
    return taken;
}


/* expand.c */
void expand(TexState *s);
bool is_expandable(int cmd);
void macro_call(TexState *s);
void conditional(TexState *s);
void insert_relax(TexState *s);
TokList *the_toks(TexState *s);
TokList *the_toks_in_text(TexState *s);              /* \the in an expanding text: a root line number becomes a line mark (5.27) */
void ins_the_toks(TexState *s);
/* line marks (docs/tex-core-roadmap.md 5.27): turned into digits where a list is read, printed or compared, reading the line's cell */
enum { LINE_DIGITS_MAX = 24 };
size_t line_number_digits(long line, char *digits);
size_t line_mark_digits(TexState *s, Token mark, char *digits);
size_t line_mark_digits_unread(TexState *s, Token mark, char *digits);
TokList *line_marks_resolve(TexState *s, TokList *list);
bool line_marks_equal(TexState *s, TokList *a, TokList *b);
Token rec_line_mark(TexState *s);                    /* record.c: the mark of the line being read, or 0 where marks are not kept */
uint32_t rec_sync_id(TexState *s);                   /* record.c: the id of the line being read for cursor sync, or 0 (5.90) */
/* sync.c: the source lines of the material on the pages (cursor sync, roadmap 5.90) */
void sync_list_begins(TexState *s, NestFrame *f);
void sync_line_read(TexState *s);
NodeSync *sync_tags_of_list(const NodeVec *list, const uint32_t *pairs, uint32_t n, const uint32_t *cols, uint32_t ncols, bool adjusting);
/* columns (5.91): of the token just read, of a node just appended to the innermost list, of a ligature made of its last nodes; and a
 * box's columns read node by node (sync_col_next, called for every index of its list in order) */
uint32_t sync_token_col(const TexState *s);
void sync_expansion_from_line(TexState *s);
/* A control sequence (or active character) is expanded: when it was read from the line, what its expansion typesets has its column
 * (sync.c). One read from a token list has none to note, unless it was put back with one; that test is made here, at every expansion. */
static inline void sync_expansion_begins(TexState *s) {
    if (s->rec == NULL || s->input_length == 0) {
        return;
    }
    const InputLevel *top = s->input_top;
    if (top->kind == LV_TOKENS && !(top->token_type == TT_BACKED_UP && top->sync_col != SYNC_COL_NONE)) {
        return;
    }
    sync_expansion_from_line(s);
}
void sync_col_set(TexState *s, uint32_t at, uint32_t col);
void sync_col_ligature(TexState *s, uint32_t at);
uint32_t sync_node_chars(const Node *p);        /* the characters a node is made of: a ligature's, else 1 */
typedef struct { const NodeSync *t; uint32_t kp, kc; bool has_last; uint32_t last, last_n, glue; } SyncColCursor;
void sync_col_begin(SyncColCursor *c, const NodeSync *t);
uint32_t sync_col_next(SyncColCursor *c, uint32_t index, const Node *p);
NodeSync *sync_tags_of_frame(const NestFrame *f, bool adjusting);
/* The tags of the box the last hpack made (`count` items), from those made of its list before (taken): moved past the native words it
 * merged (s->pack_merges) */
NodeSync *sync_tags_merged(const TexState *s, NodeSync *tags, uint32_t count);
NodeSync *sync_tags_of_display(const TexState *s);
void sync_unpacked(TexState *s, const Node *box, size_t base, bool (*dropped)(const Node *));
void conv_toks(TexState *s);
void pass_text(TexState *s);
void pop_cond(TexState *s);
TokList *str_toks(const TexState *s, const StrBuf *text);
void print_text_codes(TexState *s, const uint8_t *text, size_t length);
void scan_tokens(TexState *s);

/* exec.c */
void main_control(TexState *s);
void prefixed_command(TexState *s);
void new_save_level(TexState *s, int group);
void unsave(TexState *s);
bool is_assignment_cmd(int cmd);
void cell_assign_ex(TexState *s, Cell cell, Value value, bool global, bool fresh);
void show_save_groups(TexState *s);
void print_group(TexState *s, int group, int level, long line, bool entered);
void show_whatever(TexState *s);
void final_cleanup(TexState *s);
void issue_message(TexState *s);
void cs_define_tokens(TexState *s, NameId id, TokList *list, int flags, bool global);

/* tree.c */
typedef enum { TREE_ABSENT, TREE_FOUND, TREE_FAILED } TreeResult;
/* Makes the tree ready (pins TeX Live's catalogue on first use, texlive.c; nothing with NUTEX_TEXMF). False with the reason. */
bool tree_prepare(char *why, size_t why_size);
const char *tree_roots(void);                /* NUTEX_TEXMF, or the fetched tree's roots (after tree_prepare) */
/* A file of the tree under `sub` (tex, fonts/tfm, ...), its index kept in *cache: TREE_FOUND with its path (a new string), its
 * package fetched first; TREE_ABSENT when the tree has no such file; TREE_FAILED with the reason when the index cannot be had or the
 * file cannot be fetched. */
TreeResult tree_get(TreeIndex **cache, const char *sub, const char *name, char **path, char *why, size_t why_size);
/* Whether the tree has the file, without fetching it. */
TreeResult tree_probe(TreeIndex **cache, const char *sub, const char *name, char *why, size_t why_size);
/* tree_get in a run: the path or NULL; a failure ends the job (tex_fetch_failed). */
char *tree_find_in(TexState *s, TreeIndex **cache, const char *sub, const char *name);
void tree_free(TreeIndex *tree);
/* Before the pdftex.map line of the TFM font `font` is looked for: fetches the packages whose map files give it (texlive.c). */
void tree_font_map(TexState *s, const char *font);
/* Changes when packages were fetched: pdftex.map may have more lines then. */
unsigned long tree_generation(void);
/* Before the format `format` (pdflatex, xelatex) is built from the fetched tree: fetches what its build reads, all at once
 * (texlive_prefetch_format; nothing with NUTEX_TEXMF). False with the reason. */
bool tree_prefetch_format(const char *format, char *why, size_t why_size);
/* After the format `format` was built: what its build read is recorded for the next build of it (texlive_record_format). */
void tree_record_format(const char *format);

/* files.c */
bool file_read_all(const char *path, uint8_t **data, size_t *length);
void start_input(TexState *s);
void open_close_in(TexState *s);
void files_flush(TexState *s);
/* Virtual files for shell.c: the last at `path` (of any kind; the lookup is a read of the directory), or -1; the content of one (a read);
 * a new one with name `name` (VFileKind) holding these bytes (an effect the recorder replays). */
long vfile_lookup(TexState *s, const char *path);
uint32_t vfile_read(TexState *s, long index);
long vfile_add(TexState *s, const char *name, const uint8_t *data, size_t length);
/* shell.c: \write18 with these tokens (expanded), at once or at shipout. True when the command was stopped (the build is
 * interrupted): the caller frees what it holds and calls rec_shell_interrupted, which does not return */
bool shell_write(TexState *s, const TokList *expanded);
/* shell.c: a pipe of pdfTeX's (\input|"command", \openin to |"command", with --shell-escape): runs `command` (freed here, also when the
 * job ends here) as \write18 would, and gives what it wrote on its standard output in *data and *length (freed by the caller). True
 * when the command was stopped (the build is interrupted): the caller frees what it holds and calls rec_shell_interrupted. */
bool shell_pipe(TexState *s, char *command, uint8_t **data, size_t *length);
int read_state(TexState *s, long i);
long file_mtime(TexState *s, const char *path);
void rec_vop_new(TexState *s, const char *name);
void rec_vop_item(TexState *s, PdfItem *item);       /* a shipped page or document text is an effect (pdfout.c) */
void rec_vop_append(TexState *s, long index, const uint8_t *bytes, size_t length);
enum { PRINT_LOG, PRINT_BOTH, PRINT_TERM };            /* where a character of the transcript goes (print.c) */
void rec_print_char(TexState *s, int dest, int c);
void rec_print_ln(TexState *s, int dest);
void rec_print_uncounted(TexState *s, int dest, int c);
void rec_print_nl(TexState *s, int dest, bool term_counts, bool file_counts);
void rec_print_gap(TexState *s, int dest, long limit, bool term_counts, bool space_is_ln);
bool rec_print_mark(TexState *s, int dest, Token mark);
void rec_read_written(TexState *s, Cell cell);      /* a read of a cell this piece wrote without reading it (files.c, pdfext.c) */
bool file_disk_bytes(TexState *s, const char *disk_path, uint8_t **data, size_t *length);   /* (files.c: no read noted) */
bool read_file_any(TexState *s, const char *path, uint8_t **data, size_t *length);
typedef enum { FILE_ID_NONE, FILE_ID_VIRTUAL, FILE_ID_DISK } FileIdKind;
typedef struct { FileIdKind kind; uint32_t id; } FileIdentity;
void file_identity(TexState *s, const char *path, FileIdentity *out);   /* the reads of a lookup, and what it found */
void manifest_note(TexState *s, const char *name, const uint8_t *data, size_t length, bool missing);
bool find_input_file(TexState *s, const char *name, char **found, uint8_t **data, size_t *length, bool size_only);
bool pdf_convert(TexState *s, int code, StrBuf *out);
void read_toks(TexState *s, long n, NameId r, bool global, bool line_mode);
void do_extension(TexState *s);
void files_free(TexState *s);

/* ident.c */
uint32_t blob_intern(TexState *s, const uint8_t *data, size_t length);
const Blob *blob_get(TexState *s, uint32_t id);
uint32_t vchain_intern(TexState *s, uint32_t parent, const uint8_t *bytes, size_t length);
/* What the FILE cells of a path hold. FPATH_FILE: a file TeX reads, its content id (a blob, 0 when there is none) and its date + 1. The
 * others are what a shell command saw (shell.c), in the first cell (the second is 0): FPATH_META, the kind and size of a path of the
 * working directory (a blob); FPATH_LIST, the names in a directory of it (a blob); FPATH_STAT, lstat's identity of a path outside it (a
 * blob); FPATH_UNTRACKED, a value that is new at every look, for a command whose inputs are not known. */
typedef enum { FPATH_FILE, FPATH_META, FPATH_LIST, FPATH_STAT, FPATH_UNTRACKED } FpathKind;
enum { FPATH_KINDS = 5 };
long fpath_id(TexState *s, const char *path);
long fpath_kind_id(TexState *s, const char *path, FpathKind kind);
void fpaths_refresh(TexState *s, void (*changed)(void *context, Cell cell, Value old_value), void *context);
void ident_free(TexState *s);

/* MD5 (pdfprim.c): at once, or in pieces; a TexMd5 may be copied and the copy continued */
typedef struct {
    uint32_t state[4];
    uint64_t length;            /* bytes taken so far */
    uint8_t block[64];          /* the bytes of an unfinished block */
    size_t filled;
} TexMd5;
void tex_md5_init(TexMd5 *m);
void tex_md5_update(TexMd5 *m, const uint8_t *data, size_t length);
void tex_md5_final(TexMd5 *m, uint8_t out[16]);
void tex_md5(const uint8_t *data, size_t length, uint8_t out[16]);
/* seed for the random primitives, clock, date */
void init_date_and_time(TexState *s);

/* node.c / show.c / pack.c / font.c / build.c / hlist.c (M4) */
long tex_round(double r);                                   /* Pascal's round, as web2c's zround */
long tex_xn_over_d(TexState *s, long x, long n, long d);    /* TeX's xn_over_d, setting arith_error on overflow */
void print_skip_param(TexState *s, int n);
void print_mark_tokens(TexState *s, const TokList *toks);
void print_font_and_char(TexState *s, const Node *p);
void short_display(TexState *s, const NodeList *l);
void show_box_list(TexState *s, const NodeList *l, long depth, long breadth);
void show_box_node(TexState *s, Node *node);                /* show_box with \showboxdepth and \showboxbreadth */
void show_box_vec(TexState *s, const NodeVec *v);
void short_display_nodes(TexState *s, Node *const *items, size_t count);
void show_box_brief(TexState *s, Node *node);
long badness(long t, long s);
/* material hpack takes out of a line: after the box (insertions, marks, \vadjust) and before it (pdfTeX's \vadjust pre) */
typedef struct { NodeVec post, pre; } AdjustLists;
void adjust_free(AdjustLists *a);
void adjust_append(TexState *s, AdjustLists *a, bool pre);   /* appends one of the lists to the current vertical list */
Node *hpack(TexState *s, NodeVec *list, long w, int m, AdjustLists *adjust);
Node *vpackage(TexState *s, NodeVec *list, long h, int m, long maxdepth);
void fonts_init(TexState *s);
void fonts_free(TexState *s);
void print_font_id(TexState *s, long f);                    /* print_esc(font_id_text(f)) */
void print_font_name(TexState *s, long f);                  /* the name, and " at size" when not the design size */
void new_font(TexState *s, bool global);
void copy_font_command(TexState *s, bool global, bool letterspace);

/* pdfexp.c: font expansion and protrusion (roadmap 5.19) */
enum { FIC_FIRST = 2, FIC_LP = 2, FIC_RP, FIC_EF, FIC_KNBS, FIC_STBS, FIC_SHBS, FIC_KNBC, FIC_KNAC, FIC_TAG };
long font_code_get(TexState *s, long f, int fic);
void font_code_set(TexState *s, long f, int fic);
void pdf_no_ligatures(TexState *s);
void pdf_font_expand(TexState *s);
typedef struct { long step, max_stretch, max_shrink; } ExpCtx;      /* pdfTeX's cur_font_step, max_stretch_ratio, max_shrink_ratio (-1: not set yet) */
void expand_ctx_init(ExpCtx *x);
void expand_check_font(TexState *s, ExpCtx *x, long f);
void pdf_glyph_table_fold(TexState *s, StrBuf *out);                       /* the \\pdfglyphtounicode map a format is dumped with (pdfout.c) */
int32_t char_expand_stretch(TexState *s, long f, int c);
int32_t char_expand_shrink(TexState *s, long f, int c);
int32_t kern_for_pair(TexState *s, const Node *left, const Node *right, int32_t width, bool stretching);
int32_t kern_expand_stretch(TexState *s, const Node *left, const Node *right, int32_t width);
int32_t kern_expand_shrink(TexState *s, const Node *left, const Node *right, int32_t width);
long expansion_fraction(const ExpCtx *c, int32_t x, int32_t fs, int32_t fh);
enum { PC_CHAR, PC_BOX, PC_SKIP, PC_STOP };
int32_t round_mul_div(int32_t x, long n, long d);
int32_t char_protrusion(TexState *s, const Node *c, int side);       /* side 0: left, 1: right */
Node *new_margin_kern_node(TexState *s, int32_t w, const Node *c, int side);
int pc_class(const TexState *s, const Node *p);
const Node *pc_search_left(const TexState *s, Node *const *a, size_t n, bool *through);
const Node *pc_search_right(const TexState *s, Node *const *a, size_t n, bool *through);
void pdf_conv_fontsize(TexState *s, StrBuf *out);
void pdf_conv_marginkern(TexState *s, StrBuf *out, bool left);
NameId font_cs(TexState *s, long f);
void font_cs_register(TexState *s, NameId id, long f);
long font_cs_font(const TexState *s, NameId id);       /* the font a hidden font name stands for, or -1 */
void char_warning(TexState *s, long f, int c);
void draft_mark(TexState *s, NameId name);                  /* draft.c: draws an undefined control sequence in red where main_control met it */
Node *char_node(TexState *s, long f, int c);
Node *new_character(TexState *s, long f, int c);
bool find_font_dimen(TexState *s, bool writing, Cell *out);
long cur_font(TexState *s);

uint32_t box_intern(TexState *s, Node *owned);              /* the table takes the reference; returns the entry index */
Node *box_fetch(TexState *s, long n);                       /* the box in register n (borrowed), or NULL if void */
void box_define(TexState *s, long n, Node *box, bool global);   /* \setbox: takes the reference */

#define CURF(s) (&(s)->nest[(s)->nest_len - 1])
void nest_init(TexState *s);
void nest_reset(TexState *s);
void nest_free(TexState *s);
void push_nest(TexState *s, int mode);
void pop_nest(TexState *s);
void nest_add_trap(TexState *s);                            /* the last box of the list swallows what is appended later */
void nest_settle_traps(TexState *s);
long get_prev_depth(TexState *s);
void set_prev_depth(TexState *s, long v);
long get_prev_graf(TexState *s);
void set_prev_graf(TexState *s, long v);
void page_build(TexState *s);
void tail_append(TexState *s, Node *n);                     /* takes the reference */
void tail_refresh(TexState *s);                             /* the last node of the outer list was filled in after it was appended */
Node *tail_node(TexState *s);                               /* last node of the current list, or NULL */
Node *new_glue_node(TexState *s, long spec, int subtype);
Node *shared_leaf(TexState *s, int type, int subtype, int32_t width, int32_t a, long b);
Node *new_param_glue(TexState *s, int param);
Node *new_kern_node(TexState *s, long w, int subtype);
Node *new_penalty_node(TexState *s, long p);
void normal_paragraph(TexState *s);
void get_r_token(TexState *s);
void scan_file_name(TexState *s, StrBuf *out);
/* scan_file_name, saying whether the name had a quote and whether it ended inside quotes (XeTeX's file_name_quote_char) */
void scan_file_name_quoted(TexState *s, StrBuf *out, bool *any_quote, bool *open_quote);
void begin_box(TexState *s, long box_context);
void scan_box(TexState *s, long box_context);
void box_end(TexState *s, long box_context, AdjustLists *adjust);
void package(TexState *s, int c);
void append_glue(TexState *s);
void append_kern(TexState *s);
void append_penalty(TexState *s);
Node *scan_rule_spec(TexState *s);
void delete_last(TexState *s);
void unpackage(TexState *s);
void make_mark(TexState *s);
void begin_insert_or_adjust(TexState *s);
void head_for_vmode(TexState *s);
void back_to_paragraph(TexState *s);
void show_activities(TexState *s);
void report_illegal_case(TexState *s);
void off_save(TexState *s);
void do_assignments(TexState *s);
void alter_box_dimen(TexState *s);
void insert_dollar_sign(TexState *s);
void you_cant(TexState *s);
void end_graf(TexState *s);
void handle_box_group_end(TexState *s);                     /* the right brace of a box, insert or discretionary group */
bool is_char_cmd(int cmd);

/* paragraphs (M5): build.c, linebreak.c, hyph.c */
void append_to_vlist(TexState *s, Node *b);
void new_graf(TexState *s, bool indented);
void indent_in_hmode(TexState *s);
void fix_language(TexState *s);
void line_break(TexState *s, bool display);
void lb_free(TexState *s);
long tex_fract(TexState *s, long x, long n, long d, long max_answer);
void new_patterns(TexState *s);
void new_hyph_exceptions(TexState *s);
enum { HK_PATTERN_ = 1, HK_EXCEPTION_, HK_CODES_, HK_CSTACK_, HK_LINK_, HK_MATCH_, HK_DEST_SEEN_, HK_SHIPCARRY_, HK_MAP_SEEN_, HK_DVNAMED_ };
uint32_t ident_intern(TexState *s, uint32_t parent, int kind, int flags, const uint8_t *data, size_t length);
const HyphNode *ident_node(TexState *s, uint32_t id);
const HyphNode *hyph_node(TexState *s, HyphTable *t, uint32_t id);
uint64_t hyph_node_hash(uint32_t parent, int kind, int lang, const uint8_t *data, size_t length);   /* what a node is found by */
uint32_t hyph_table_append(HyphTable *t, uint32_t parent, int kind, int lang, const uint8_t *data, size_t length);   /* session.c */    /* node `id` of a table, decoded if it is not yet */
bool fmt_node_decode(HyphTable *t, size_t i, HyphNode *out);   /* fmt.c: node i of a table loaded from a snapshot */
int hyph_lc_code(TexState *s, int lang, int c);
bool hyph_find(TexState *s, int lang, const int *hc, int hn, uint8_t *hyf, int l_hyf, int r_hyf);
long cur_lang_value(TexState *s);
int norm_min(long h);
void hyph_free(TexState *s);

/* alignments (M7): align.c */
bool align_insert_template(TexState *s);                    /* get_next met an & or \cr that ends an entry */
void init_align(TexState *s);
/* alignments in displays: math.c */
void math_check_display_align(TexState *s);
long math_enclosing_prev_depth(TexState *s);
void math_finish_display_align(TexState *s, NodeVec *rows, long pd, bool trailing_box);
void do_endv(TexState *s);
void align_group_end(TexState *s);                          /* right brace in an align group: "Missing \cr inserted" */
void no_align_group_end(TexState *s);                       /* right brace of \noalign */
void no_align_error(TexState *s);
void omit_error(TexState *s);
void align_free_all(TexState *s);
bool align_in_progress(const TexState *s);
void scan_spec(TexState *s, int group, long *spec_code, long *dimen);

bool hmode_chars(TexState *s, bool cancel_boundary, uint32_t first_col);        /* the main loop for characters; true = process the current token again */
void append_normal_space(TexState *s);
void app_space(TexState *s);
void append_italic_correction(TexState *s);
void make_accent(TexState *s);
void append_discretionary(TexState *s);
void build_discretionary(TexState *s);

/* math (M6): math.c, mlist.c */
bool math_command(TexState *s, int cmd, int am);            /* main_control's hook: true when the command was a math one */
void init_math(TexState *s);
void after_math(TexState *s);
void math_right_brace(TexState *s);                         /* the right brace of a math, \vcenter or \mathchoice group */
void math_extra_right_brace(TexState *s);                   /* "Extra }, or forgotten $" and "... \right" */
void scan_spec(TexState *s, int group, long *spec_code, long *dimen);
NodeVec math_to_hlist(TexState *s, NodeList *mlist, int style, bool penalties, MathCols *cols);
int math_fonts_status(TexState *s);
long math_quad_text(TexState *s);

/* pages (M8): page.c, pdfout.c */
void page_builder_free(TexState *s);
void page_defer_begin(TexState *s);
void page_defer_end(TexState *s);
bool page_deferred(const TexState *s);
void output_group_end(TexState *s);                         /* the right brace that ends an output routine */
bool its_all_over_page(TexState *s);                        /* \end in outer vertical mode: true when the job may end */
long page_dimen_value(TexState *s, long m);                 /* \pagegoal ... \pagedepth */
void print_totals(TexState *s);
void show_page_status(TexState *s);                         /* "### current page:" of \showlists */
TokList *mark_text(TexState *s, long cls, int k, bool *is_null);   /* \topmark ... \splitbotmarks: the tokens, NULL when null or empty */
Node *vsplit(TexState *s, long n, long h);
void ship_out(TexState *s, Node *p);                        /* takes the reference to the box */
void ship_blank_page(TexState *s);                          /* the end of a job that shipped no page: one blank page (DEVIATIONS.md) */
TokList *shipout_expand(TexState *s, TokList *tokens);      /* files.c: expands the tokens of a deferred write */
void pdf_extension(TexState *s, long code);
/* pdfext.c (M11) */
PdfItem *ship_xform(TexState *s, Node *box);               /* page.c: a box as a form XObject item */
void pdf_cstack_enter_form(TexState *s, uint32_t *saved);
void pdf_cstack_leave_form(TexState *s, const uint32_t *saved);
/* vf.c */
struct VfCache;
typedef struct { void *ctx; void (*put_char)(void *ctx, long font, int code, int32_t h, int32_t v);
                 void (*put_rule)(void *ctx, int32_t h, int32_t v_bottom, int32_t w, int32_t ht);
                 void (*special)(void *ctx, const uint8_t *text, size_t len, int32_t h, int32_t v); } VfSink;
bool vf_probe(TexState *s, struct VfCache **cache, long f);
int32_t vf_fix_scaled(const uint8_t bytes[4], int32_t z);
void vf_char(TexState *s, struct VfCache **cache, long f, int code, int32_t h0, int32_t v0, VfSink *sink);
void vf_cache_free(struct VfCache *c);
void prepare_mag(TexState *s);                              /* scan.c: TeX's check of \mag */
/* pdfTeX's object numbers (pdfext.c, "object numbers") */
long pdf_allocate_object_number(TexState *s);                   /* reads the counter: a number TeX sees */
long pdf_objects_peek(const TexState *s);                       /* the counter, without a read (the writer) */
void pdf_objects_add(TexState *s, long numbers, long streamed); /* numbers taken and objects put into object streams, without a read */
void pdf_check_version(TexState *s);                            /* check_pdfversion: fixes the version and \pdfobjcompresslevel */
long pdf_streamed(TexState *s, int level);                      /* 1 when an object of that compression level goes into a stream */
void pdf_object_written(TexState *s, int level);                /* an object written under a number taken before */
void pdf_page_shipped(TexState *s, long page);                  /* page `page` is shipped: its number, unless reserved */
void pdf_destination_name_used(TexState *s, const uint8_t *name, size_t length);
void pdf_object_referred(TexState *s, long n);                  /* \pdfrefobj n in a shipped page or form */
/* image n is written: what its writing takes of the numbers, with its page group (a PDF page's) as an object, copied, or none */
typedef enum { IMAGE_WRITE_NO_GROUP, IMAGE_WRITE_GROUP_OBJECT, IMAGE_WRITE_GROUP_INLINE } ImageWriteGroup;
void pdf_image_written(TexState *s, long image, ImageWriteGroup group);
bool pdf_xform_pending(TexState *s, long form);                 /* a form not shipped yet that a shipped page or form refers to */
void pdf_xform_ship(TexState *s, long form);                    /* ships it (page.c, ship_xform) */
/* pdfout.c: the font descriptor ("file slant extend") of the font that replaces a Type 1 font of an included PDF, from the font map */
bool pdf_font_replacement(TexState *s, const char *base, size_t base_length, char *key, size_t key_cap);
long pdf_last_link(TexState *s);
long pdf_last_annot(TexState *s);
long pdf_page_objnum(TexState *s, long page);
void pdf_obj_command(TexState *s, bool immediate);
void pdf_refobj_command(TexState *s);
void pdf_xform_command(TexState *s, bool immediate);
void pdf_refxform_command(TexState *s);
void pdf_refximage_command(TexState *s);
void pdf_ximage_command(TexState *s, bool immediate);
void xetex_picture_command(TexState *s, bool is_pdf);                       /* \XeTeXpicfile and \XeTeXpdffile (pdfext.c) */
/* xdvipdfmx's named objects (pdfext.c, "named objects of xdvipdfmx"): the state of a name (texts in the identity table: valid until it
 * grows), the number of a name (one reserved, written null unless it is made, when it has none: a reference), the number a name will
 * be made under (its reserved one, else a new one), and a new state (an object or a stream is written: its last state wins) */
enum { DVN_NONE, DVN_RESERVED, DVN_OBJECT, DVN_STREAM, DVN_FORM, DVN_IMAGE };
typedef struct {
    int kind;
    long num;
    const uint8_t *text;        /* an object: its text; a stream: the entries of its dictionary */
    size_t length;
    const uint8_t *text2;       /* a stream: its data */
    size_t length2;
} DvNamed;
void pdf_dvnamed_get(TexState *s, const uint8_t *name, size_t length, DvNamed *out);
long pdf_dvnamed_reference(TexState *s, const uint8_t *name, size_t length);
long pdf_dvnamed_number(TexState *s, const uint8_t *name, size_t length);
void pdf_dvnamed_set(TexState *s, const uint8_t *name, size_t length, int kind, long num, const uint8_t *text, size_t text_length,
                     const uint8_t *text2, size_t text2_length);
long pdf_special_image(TexState *s, const char *name, long page, StrBuf *attr, double *w_bp, double *h_bp); /* pdf:image (pdfext.c) */
void pdf_annot_command(TexState *s);
void pdf_startlink_command(TexState *s);
void pdf_endlink_command(TexState *s);
void pdf_runninglink_command(TexState *s, bool on);
void pdf_dest_command(TexState *s);
bool pdf_dest_accept(TexState *s, const Node *destination);
void pdf_outline_command(TexState *s);
void pdf_savepos_command(TexState *s);
void pdf_catalog_command(TexState *s);
void pdf_text_item_command(TexState *s, int kind);
void pdf_map_command(TexState *s, bool is_file);
long pdf_pageref(TexState *s);
/* colour stacks */
long pdf_colorstack_init(TexState *s);                                       /* \pdfcolorstackinit: scans its arguments, returns the stack number */
void pdf_colorstack_scan(TexState *s);                                       /* \pdfcolorstack: appends the whatsit */
Node *pdf_colorstack_push_node(TexState *s, long stack, TokList *colour);   /* a \pdfcolorstack push whatsit, not yet appended */
Node *pdf_colorstack_pop_node(TexState *s, long stack);
bool pdf_cstack_ship(TexState *s, const Node *w, StrBuf *text, int *mode);   /* the whatsit at shipout: the literal to write, if any */
enum { CSA_SET, CSA_PUSH, CSA_POP, CSA_CURRENT };                            /* the actions on a colour stack */
bool pdf_cstack_special(TexState *s, int action, const uint8_t *colour, size_t length, StrBuf *text, int *mode); /* xdvipdfmx colour, stack 0 */
void pdf_dvipdfmx_outline(TexState *s, long level, bool closed, const uint8_t *title, size_t title_len, const uint8_t *action,
                          size_t action_len);                               /* pdf:outline */
void pdf_dvipdfmx_text_item(TexState *s, int kind, const uint8_t *text, size_t length); /* pdf:docinfo, pdf:docview, pdf:put @catalog */
long pdf_cstack_total(TexState *s);                                          /* number of stacks, stack 0 included */
bool pdf_cstack_page_start(TexState *s, long n, StrBuf *text, int *mode);    /* the literal stack n writes at the top of a page, if any */                  /* pdfout.c: \pdfliteral, \pdfsave, \pdfrestore, \pdfsetmatrix, \pdfinfo, \pdfcatalog */
void out_what(TexState *s, Node *whatsit);                  /* files.c: a deferred \write, \openout or \closeout met by \shipout */
long node_memory_measure(const TexState *s);
bool node_memory_exhausted(TexState *s, long limit);
bool pdf_output_failed(TexState *s);                       /* a fatal error while writing PDF: no file is produced */
void print_pages_written(TexState *s);                      /* the end of the log: "No pages of output." or "Output written on ..." */
#endif

/* fmt.c: the format snapshot (5.8). fmt_save returns an error text or NULL. */
const char *fmt_save(TexState *s, const char *path, const uint8_t *manifest, size_t manifest_len, const char *build_id);
size_t fmt_read_header(const uint8_t *data, size_t length, char **build_id, const uint8_t **manifest, size_t *manifest_len);
bool fmt_load(TexState *s, const uint8_t *data, size_t length, size_t payload);
/* Whether a format was dumped by a Unicode document's INITEX (its engine byte, fmt_save): a format given with --fmt decides the kind. */
bool fmt_unicode(const uint8_t *data, size_t length, size_t payload);
void tables_rehash_after_load(TexState *s);
void init_date_and_time(TexState *s);
void fonts_free(TexState *s);
uint8_t *fmt_manifest_bytes(const TexState *s, size_t *length);
bool fmt_manifest_walk(const uint8_t *data, size_t length, bool (*check)(void *context, bool missing, const char *name, uint64_t hash, uint64_t size, int64_t mtime), void *context);
void format_dump(TexState *s);
long pdf_unif_rand(TexState *s, long x);
