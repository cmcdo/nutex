/* The state of one BibTeX run, shared by bibtex.c (input files, the string pool, the hash table, the .aux, .bst and .bib readers)
 * and bibexec.c (the stack machine that executes the .bst functions, and the .bbl output). Names follow bibtex.web, so that each
 * piece can be checked against the module it ports; the module numbers are those of bibtex.web 0.99e. */
#ifndef NUTEX_TEX_BIBTEX_INT_H
#define NUTEX_TEX_BIBTEX_INT_H

#include "bibtex.h"

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>

/* [9], [64], [160], [161] */
enum { BIB_EMPTY = 0, HASH_BASE = 1, QUOTE_NEXT_FN = 0, ANY_VALUE = 0, BIB_MISSING = 0 };
/* [26], [216] */
enum { INVALID_CODE = 127, END_OF_STRING = 127 };
/* [14], [15] and the web2c initial sizes of the arrays it grows */
enum {
    BUF_SIZE = 20000,
    MIN_PRINT_LINE = 3,
    AUX_STACK_SIZE = 20,
    MAX_BIB_FILES = 20,
    POOL_SIZE = 65000,
    MAX_CITES = 750,
    WIZ_FN_SPACE = 3000,
    SINGLE_FN_SPACE = 50,
    MAX_GLOB_STRS = 10,
    MAX_FIELDS = 5000,
    LIT_STK_SIZE = 50,
    HASH_SIZE_MIN = 5000
};
/* [31] lexical classes and identifier classes */
enum { LEX_ILLEGAL = 0, WHITE_SPACE = 1, ALPHA = 2, NUMERIC = 3, SEP_CHAR = 4, OTHER_LEX = 5 };
enum { ILLEGAL_ID_CHAR = 0, LEGAL_ID_CHAR = 1 };
/* [64] string ilks */
enum {
    TEXT_ILK = 0,
    INTEGER_ILK = 1,
    AUX_COMMAND_ILK = 2,
    AUX_FILE_ILK = 3,
    BST_COMMAND_ILK = 4,
    BST_FILE_ILK = 5,
    BIB_FILE_ILK = 6,
    FILE_EXT_ILK = 7,
    FILE_AREA_ILK = 8,
    CITE_ILK = 9,
    LC_CITE_ILK = 10,
    BST_FN_ILK = 11,
    BIB_COMMAND_ILK = 12,
    MACRO_ILK = 13,
    CONTROL_SEQ_ILK = 14
};
/* [78] command numbers */
enum { N_AUX_BIBDATA = 0, N_AUX_BIBSTYLE = 1, N_AUX_CITATION = 2, N_AUX_INPUT = 3 };
enum {
    N_BST_ENTRY = 0,
    N_BST_EXECUTE = 1,
    N_BST_FUNCTION = 2,
    N_BST_INTEGERS = 3,
    N_BST_ITERATE = 4,
    N_BST_MACRO = 5,
    N_BST_READ = 6,
    N_BST_REVERSE = 7,
    N_BST_SORT = 8,
    N_BST_STRINGS = 9
};
enum { N_BIB_COMMENT = 0, N_BIB_PREAMBLE = 1, N_BIB_STRING = 2 };
/* [89] scan results */
enum { ID_NULL = 0, SPECIFIED_CHAR_ADJACENT = 1, OTHER_CHAR_ADJACENT = 2, WHITE_ADJACENT = 3 };
/* [156] function classes */
enum {
    BUILT_IN = 0,
    WIZ_DEFINED = 1,
    INT_LITERAL = 2,
    STR_LITERAL = 3,
    FIELD = 4,
    INT_ENTRY_VAR = 5,
    STR_ENTRY_VAR = 6,
    INT_GLOBAL_VAR = 7,
    STR_GLOBAL_VAR = 8
};
/* [291] literal stack types */
enum { STK_INT = 0, STK_STR = 1, STK_FN = 2, STK_FIELD_MISSING = 3, STK_EMPTY = 4 };
/* [333] built-in functions */
enum {
    N_EQUALS = 0,
    N_GREATER_THAN = 1,
    N_LESS_THAN = 2,
    N_PLUS = 3,
    N_MINUS = 4,
    N_CONCATENATE = 5,
    N_GETS = 6,
    N_ADD_PERIOD = 7,
    N_CALL_TYPE = 8,
    N_CHANGE_CASE = 9,
    N_CHR_TO_INT = 10,
    N_CITE = 11,
    N_DUPLICATE = 12,
    N_EMPTY = 13,
    N_FORMAT_NAME = 14,
    N_IF = 15,
    N_INT_TO_CHR = 16,
    N_INT_TO_STR = 17,
    N_MISSING = 18,
    N_NEWLINE = 19,
    N_NUM_NAMES = 20,
    N_POP = 21,
    N_PREAMBLE = 22,
    N_PURIFY = 23,
    N_QUOTE = 24,
    N_SKIP = 25,
    N_STACK = 26,
    N_SUBSTRING = 27,
    N_SWAP = 28,
    N_TEXT_LENGTH = 29,
    N_TEXT_PREFIX = 30,
    N_TOP_STACK = 31,
    N_TYPE = 32,
    N_WARNING = 33,
    N_WHILE = 34,
    N_WIDTH = 35,
    N_WRITE = 36,
    NUM_BLT_IN_FNS = 37
};
/* [338] foreign characters */
enum { N_I = 0, N_J = 1, N_OE = 2, N_OE_UPPER = 3, N_AE = 4, N_AE_UPPER = 5, N_AA = 6, N_AA_UPPER = 7, N_O = 8, N_O_UPPER = 9, N_L = 10,
       N_L_UPPER = 11, N_SS = 12 };
/* [365] case conversions */
enum { TITLE_LOWERS = 0, ALL_LOWERS = 1, ALL_UPPERS = 2, BAD_CONVERSION = 3 };

/* An input file, read whole: input_ln takes its lines. */
typedef struct {
    const uint8_t *data;
    size_t length;
    size_t position;
} BibIn;

typedef struct Bib {
    const BibConfig *config;
    const BibIO *io;
    BibResult *result;
    jmp_buf close_up_shop;          /* [10]: a fatal error ends the run here */
    jmp_buf bst_done;               /* [151]: the end of the .bst file found while looking for a blank line after an error */
    const char *top_aux_given;      /* the name bibtex_run was given */

    int history;                    /* [19] */
    int err_count;

    uint8_t lex_class[256];         /* [30] */
    uint8_t id_class[256];
    int char_width[256];            /* [34] */

    int buf_size;                   /* [41]-[43]: every buffer has buf_size + 1 places (web2c grows them together) */
    uint8_t *buffer;
    uint8_t *sv_buffer;             /* also name_buf [344] */
    uint8_t *ex_buf;                /* also field_vl_str [247] */
    uint8_t *out_buf;
    int *name_tok;
    uint8_t *name_sep_char;
    int last;
    int buf_ptr1;
    int buf_ptr2;
    int sv_ptr1;
    int sv_ptr2;
    int tmp_ptr;
    int tmp_end_ptr;

    uint8_t *str_pool;              /* [48] */
    int pool_size;
    int pool_ptr;
    int *str_start;
    int str_ptr;
    int max_strings;
    int p_ptr1;
    int p_ptr2;

    int hash_size;                  /* [64], [65] */
    int hash_prime;
    int hash_max;
    int end_of_def;                 /* [160] */
    int undefined;                  /* [219] */
    int *hash_next;
    int *hash_text;
    uint8_t *hash_ilk;
    int *ilk_info;                  /* also fn_info [161] */
    uint8_t *fn_type;
    int hash_used;
    bool hash_found;
    int pre_def_loc;

    int s_aux_extension;            /* [74] */
    int s_log_extension;
    int s_bbl_extension;
    int s_bst_extension;
    int s_bib_extension;
    int s_bst_area;
    int s_bib_area;
    int command_num;                /* [78] */
    int scan_result;                /* [89] */
    int token_value;                /* [91] */

    BibIn aux_file[AUX_STACK_SIZE + 1];     /* [104] */
    int aux_list[AUX_STACK_SIZE + 1];
    int aux_ptr;
    int aux_ln_stack[AUX_STACK_SIZE + 1];
    int top_lev_str;
    int aux_name_length;

    int *bib_list;                  /* [117] */
    BibIn *bib_file;
    int bib_ptr;
    int num_bib_files;
    int max_bib_files;
    bool bib_seen;
    bool bst_seen;                  /* [124] */
    int bst_str;
    BibIn bst_file;

    int *cite_list;                 /* [129] */
    int max_cites;
    int cite_ptr;
    int entry_cite_ptr;
    int num_cites;
    int old_num_cites;
    bool citation_seen;
    int cite_loc;
    int lc_cite_loc;
    int lc_xcite_loc;
    bool all_entries;
    int all_marker;

    int bbl_line_num;               /* [147] */
    int bst_line_num;

    int fn_loc;                     /* [161] */
    int wiz_loc;
    int literal_loc;
    int macro_name_loc;
    int macro_def_loc;
    int wiz_def_ptr;
    int *wiz_functions;
    int wiz_fn_space;
    int *entry_ints;
    int num_ent_ints;
    int str_ent_ptr;
    uint8_t *entry_strs;            /* entry string i, character j: entry_strs[i * (ent_str_size + 1) + j] (web2c) */
    int num_ent_strs;
    int ent_str_size;
    int glob_str_size;
    int str_glb_ptr;
    int *glb_str_ptr;
    StrBuf *global_strs;
    int *glb_str_end;
    int num_glb_strs;
    int max_glob_strs;
    int field_ptr;
    int field_parent_ptr;
    int field_end_ptr;
    int cite_parent_ptr;
    int cite_xptr;
    int *field_info;
    int max_fields;
    int num_fields;
    int num_pre_defined_fields;
    int crossref_num;

    bool entry_seen;                /* [163] */
    bool read_seen;
    bool read_performed;
    bool reading_completed;
    bool read_completed;
    int impl_fn_num;                /* [195] */

    int bib_line_num;               /* [219] */
    int entry_type_loc;
    int *type_list;
    bool type_exists;
    bool *entry_exists;
    bool store_entry;
    int field_name_loc;
    int field_val_loc;
    bool store_field;
    bool store_token;
    int right_outer_delim;
    int right_str_delim;
    bool at_bib_command;
    int cur_macro_loc;
    int *cite_info;                 /* also sorted_cites [289] */
    bool cite_hash_found;
    int preamble_ptr;
    int num_preamble_strings;
    int *s_preamble;                /* [337] */
    int bib_brace_level;            /* [247] */

    int *lit_stack;                 /* [290] */
    uint8_t *lit_stk_type;
    int lit_stk_ptr;
    int lit_stk_size;
    int cmd_str_ptr;
    int ent_chr_ptr;
    int glob_chr_ptr;
    int ex_buf_ptr;                 /* also field_end [247] */
    int ex_buf_length;
    int out_buf_ptr;
    int out_buf_length;
    bool mess_with_entries;
    int sort_cite_ptr;
    int sort_key_num;
    int brace_level;

    int b_equals;                   /* [331] */
    int b_greater_than;
    int b_less_than;
    int b_plus;
    int b_minus;
    int b_concatenate;
    int b_gets;
    int b_add_period;
    int b_call_type;
    int b_change_case;
    int b_chr_to_int;
    int b_cite;
    int b_duplicate;
    int b_empty;
    int b_format_name;
    int b_if;
    int b_int_to_chr;
    int b_int_to_str;
    int b_missing;
    int b_newline;
    int b_num_names;
    int b_pop;
    int b_preamble;
    int b_purify;
    int b_quote;
    int b_skip;
    int b_stack;
    int b_substring;
    int b_swap;
    int b_text_length;
    int b_text_prefix;
    int b_top_stack;
    int b_type;
    int b_warning;
    int b_while;
    int b_width;
    int b_write;
    int b_default;
    int blt_in_loc[NUM_BLT_IN_FNS];
    int execution_count[NUM_BLT_IN_FNS];

    int s_null;                     /* [337] */
    int s_default;
    int s_t;
    int s_l;
    int s_u;

    int pop_lit1;                   /* [344] */
    int pop_lit2;
    int pop_lit3;
    int pop_typ1;
    int pop_typ2;
    int pop_typ3;
    int sp_ptr;
    int sp_xptr1;
    int sp_xptr2;
    int sp_end;
    int sp_length;
    int sp2_length;
    int sp_brace_level;
    int ex_buf_xptr;                /* also field_start [247] */
    int ex_buf_yptr;
    int control_seq_loc;
    bool preceding_white;
    bool and_found;
    int num_names;
    int name_bf_ptr;
    int name_bf_xptr;
    int name_bf_yptr;
    int nm_brace_level;
    int num_tokens;
    bool token_starting;
    bool alpha_found;
    bool double_letter;
    bool end_of_group;
    bool to_be_written;
    int first_start;
    int first_end;
    int last_end;
    int von_start;
    int von_end;
    int jr_end;
    int cur_token;
    int last_token;
    bool use_default;
    int num_commas;
    int comma1;
    int comma2;
    int num_text_chars;
    int conversion_type;            /* [365] */
    bool prev_colon;
    int string_width;               /* [34] */
} Bib;

/* bibtex.c */
void bib_print(Bib *b, const char *text);
void bib_print_ln(Bib *b, const char *text);
void bib_print_newline(Bib *b);
void bib_print_int(Bib *b, long value);
void bib_print_char(Bib *b, int code);
void bib_print_pool_str(Bib *b, int s);
void bib_print_token(Bib *b);
void bib_log(Bib *b, const char *text);
void bib_log_int(Bib *b, long value);
void bib_log_newline(Bib *b);
void bib_mark_warning(Bib *b);
void bib_mark_error(Bib *b);
_Noreturn void bib_confusion(Bib *b, const char *text);
_Noreturn void bib_overflow(Bib *b, const char *text, long size);
void bib_buffer_overflow(Bib *b);
void bib_realloc_note(Bib *b, const char *name, long elt_size, long new_size, long old_size);
void bib_str_room(Bib *b, int size);
void bib_append_char(Bib *b, int code);
int bib_make_string(Bib *b);
void bib_flush_string(Bib *b);
void bib_unflush_string(Bib *b);
int bib_length(const Bib *b, int s);
bool bib_str_eq_str(Bib *b, int s1, int s2);
int bib_str_lookup(Bib *b, const uint8_t *buf, int j, int l, int ilk, bool insert_it);
void bib_lower_case(uint8_t *buf, int bf_ptr, int len);
void bib_upper_case(uint8_t *buf, int bf_ptr, int len);
void bib_int_to_ascii(Bib *b, long value, int int_begin, int *int_end);  /* into ex_buf */
void bib_print_bst_name(Bib *b);
void bib_bst_ln_num_print(Bib *b);
void bib_bst_warn_print(Bib *b);
void bib_print_fn_class(Bib *b, int fn_loc);

/* bibexec.c */
void bib_execute_fn(Bib *b, int ex_fn_loc);
void bib_init_command_execution(Bib *b);
void bib_check_command_execution(Bib *b);
void bib_quick_sort(Bib *b, int left_end, int right_end);
void bib_output_bbl_line(Bib *b);
void bib_bst_ex_warn_print(Bib *b);
void bib_print_stk_lit(Bib *b, int stk_lt, int stk_tp);

#endif
