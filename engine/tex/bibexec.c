/* The execution of a BibTeX style (bibtex.web modules 290-454 with the web2c changes of bibtex.ch): the literal stack, the sort, the
 * .bbl output with its line breaking, execute_fn and the 37 built-in functions. bibtex.c reads the files and calls in here for the
 * execute, iterate, reverse and sort commands. Module numbers of bibtex.web are given in the comments; the values a Pascal global
 * keeps between calls are fields of Bib, as there. */
#include "bibtex_int.h"
#include "xalloc.h"

#include <stdlib.h>
#include <string.h>

/* [35] the widths in cmr10 of the foreign characters */
enum { SS_WIDTH = 500, AE_WIDTH = 722, OE_WIDTH = 778, UPPER_AE_WIDTH = 903, UPPER_OE_WIDTH = 1014 };
/* [417], [419] */
enum { LONG_TOKEN = 3, LONG_NAME = 3 };

/* Pascal integers are 32 bits in web2c, and the .bst arithmetic wraps as it does there. */
static int wrap_add(int a, int b) {
    return (int)(int32_t)((uint32_t)a + (uint32_t)b);
}

static int wrap_sub(int a, int b) {
    return (int)(int32_t)((uint32_t)a - (uint32_t)b);
}

static int cur_cite_str(const Bib *b) {
    return b->cite_list[b->cite_ptr];
}

static uint8_t *entry_str(Bib *b, int str_ent_ptr) {
    return b->entry_strs + (size_t)str_ent_ptr * (size_t)(b->ent_str_size + 1);
}

/* ---- warnings during execution [293]-[295] ---- */

void bib_bst_ex_warn_print(Bib *b) {
    if (b->mess_with_entries) {
        bib_print(b, " for entry ");
        bib_print_pool_str(b, cur_cite_str(b));
    }
    bib_print_newline(b);
    bib_print(b, "while executing-");
    bib_bst_ln_num_print(b);
    bib_mark_error(b);
}

static void bst_ex_warn(Bib *b, const char *text) {
    bib_print(b, text);
    bib_bst_ex_warn_print(b);
}

static void bst_mild_ex_warn_print(Bib *b) {
    if (b->mess_with_entries) {
        bib_print(b, " for entry ");
        bib_print_pool_str(b, cur_cite_str(b));
    }
    bib_print_newline(b);
    bib_print(b, "while executing");
    bib_bst_warn_print(b);
}

static void bst_mild_ex_warn(Bib *b, const char *text) {
    bib_print(b, text);
    bst_mild_ex_warn_print(b);
}

static void bst_cant_mess_with_entries_print(Bib *b) {
    bst_ex_warn(b, "You can't mess with entries here");
}

/* ---- sorting [300]-[306] ---- */

static void swap_cites(Bib *b, int swap1, int swap2) {
    int innocent_bystander = b->cite_info[swap2];
    b->cite_info[swap2] = b->cite_info[swap1];
    b->cite_info[swap1] = innocent_bystander;
}

static bool less_than(Bib *b, int arg1, int arg2) {
    uint8_t *s1 = entry_str(b, arg1 * b->num_ent_strs + b->sort_key_num);
    uint8_t *s2 = entry_str(b, arg2 * b->num_ent_strs + b->sort_key_num);
    int char_ptr = 0;
    for (;;) {
        int char1 = s1[char_ptr];
        int char2 = s2[char_ptr];
        if (char1 == END_OF_STRING) {
            if (char2 != END_OF_STRING) {
                return true;
            }
            if (arg1 < arg2) {
                return true;
            }
            if (arg1 > arg2) {
                return false;
            }
            bib_confusion(b, "Duplicate sort key");
        }
        if (char2 == END_OF_STRING) {
            return false;
        }
        if (char1 < char2) {
            return true;
        }
        if (char1 > char2) {
            return false;
        }
        char_ptr += 1;
    }
}

enum { SHORT_LIST = 10, END_OFFSET = 4 };

void bib_quick_sort(Bib *b, int left_end, int right_end) {
    if (right_end - left_end < SHORT_LIST) {
        /* [304] */
        for (int insert_ptr = left_end + 1; insert_ptr <= right_end; ++insert_ptr) {
            for (int right = insert_ptr; right >= left_end + 1; --right) {
                if (less_than(b, b->cite_info[right - 1], b->cite_info[right])) {
                    break;
                }
                swap_cites(b, right - 1, right);
            }
        }
        return;
    }
    /* [305] */
    int left = left_end + END_OFFSET;
    int middle = (left_end + right_end) / 2;
    int right = right_end - END_OFFSET;
    if (less_than(b, b->cite_info[left], b->cite_info[middle])) {
        if (less_than(b, b->cite_info[middle], b->cite_info[right])) {
            swap_cites(b, left_end, middle);
        } else if (less_than(b, b->cite_info[left], b->cite_info[right])) {
            swap_cites(b, left_end, right);
        } else {
            swap_cites(b, left_end, left);
        }
    } else if (less_than(b, b->cite_info[right], b->cite_info[middle])) {
        swap_cites(b, left_end, middle);
    } else if (less_than(b, b->cite_info[right], b->cite_info[left])) {
        swap_cites(b, left_end, right);
    } else {
        swap_cites(b, left_end, left);
    }
    /* [306] */
    int partition = b->cite_info[left_end];
    left = left_end + 1;
    right = right_end;
    do {
        while (less_than(b, b->cite_info[left], partition)) {
            left += 1;
        }
        while (less_than(b, partition, b->cite_info[right])) {
            right -= 1;
        }
        if (left < right) {
            swap_cites(b, left, right);
            left += 1;
            right -= 1;
        }
    } while (left != right + 1);
    swap_cites(b, left_end, right);
    bib_quick_sort(b, left_end, right - 1);
    bib_quick_sort(b, left, right_end);
}

/* ---- the literal stack [307]-[320] ---- */

static void push_lit_stk(Bib *b, int push_lt, int push_type) {
    b->lit_stack[b->lit_stk_ptr] = push_lt;
    b->lit_stk_type[b->lit_stk_ptr] = (uint8_t)push_type;
    if (b->lit_stk_ptr == b->lit_stk_size) {
        int new_size = b->lit_stk_size + LIT_STK_SIZE;
        bib_realloc_note(b, "lit_stack", 4, new_size, b->lit_stk_size);
        bib_realloc_note(b, "lit_stk_type", 1, new_size, b->lit_stk_size);
        b->lit_stack = xrealloc(b->lit_stack, (size_t)(new_size + 1) * sizeof *b->lit_stack);
        b->lit_stk_type = xrealloc(b->lit_stk_type, (size_t)(new_size + 1));
        b->lit_stk_size = new_size;
    }
    b->lit_stk_ptr += 1;
}

/* [308]: the string just popped goes back on the stack */
static void repush_string(Bib *b) {
    if (b->lit_stack[b->lit_stk_ptr] >= b->cmd_str_ptr) {
        bib_unflush_string(b);
    }
    b->lit_stk_ptr += 1;
}

static void pop_lit_stk(Bib *b, int *pop_lit, int *pop_type) {
    if (b->lit_stk_ptr == 0) {
        bst_ex_warn(b, "You can't pop an empty literal stack");
        *pop_type = STK_EMPTY;
        return;
    }
    b->lit_stk_ptr -= 1;
    *pop_lit = b->lit_stack[b->lit_stk_ptr];
    *pop_type = b->lit_stk_type[b->lit_stk_ptr];
    if (*pop_type == STK_STR && *pop_lit >= b->cmd_str_ptr) {
        if (*pop_lit != b->str_ptr - 1) {
            bib_confusion(b, "Nontop top of string stack");
        }
        bib_flush_string(b);
    }
}

void bib_print_stk_lit(Bib *b, int stk_lt, int stk_tp) {
    switch (stk_tp) {
    case STK_INT:
        bib_print_int(b, stk_lt);
        bib_print(b, " is an integer literal");
        break;
    case STK_STR:
        bib_print(b, "\"");
        bib_print_pool_str(b, stk_lt);
        bib_print(b, "\" is a string literal");
        break;
    case STK_FN:
        bib_print(b, "`");
        bib_print_pool_str(b, b->hash_text[stk_lt]);
        bib_print(b, "' is a function literal");
        break;
    case STK_FIELD_MISSING:
        bib_print(b, "`");
        bib_print_pool_str(b, stk_lt);
        bib_print(b, "' is a missing field");
        break;
    case STK_EMPTY:
        bib_confusion(b, "Illegal literal type");
    default:
        bib_confusion(b, "Unknown literal type");
    }
}

/* [312] */
static void print_wrong_stk_lit(Bib *b, int stk_lt, int stk_tp1, int stk_tp2) {
    if (stk_tp1 == STK_EMPTY) {
        return;
    }
    bib_print_stk_lit(b, stk_lt, stk_tp1);
    switch (stk_tp2) {
    case STK_INT:
        bib_print(b, ", not an integer,");
        break;
    case STK_STR:
        bib_print(b, ", not a string,");
        break;
    case STK_FN:
        bib_print(b, ", not a function,");
        break;
    case STK_FIELD_MISSING:
    case STK_EMPTY:
        bib_confusion(b, "Illegal literal type");
    default:
        bib_confusion(b, "Unknown literal type");
    }
    bib_bst_ex_warn_print(b);
}

/* [313] */
static void print_lit(Bib *b, int stk_lt, int stk_tp) {
    switch (stk_tp) {
    case STK_INT:
        bib_print_int(b, stk_lt);
        bib_print_newline(b);
        break;
    case STK_STR:
        bib_print_pool_str(b, stk_lt);
        bib_print_newline(b);
        break;
    case STK_FN:
        bib_print_pool_str(b, b->hash_text[stk_lt]);
        bib_print_newline(b);
        break;
    case STK_FIELD_MISSING:
        bib_print_pool_str(b, stk_lt);
        bib_print_newline(b);
        break;
    case STK_EMPTY:
        bib_confusion(b, "Illegal literal type");
    default:
        bib_confusion(b, "Unknown literal type");
    }
}

/* [314] */
static void pop_top_and_print(Bib *b) {
    int stk_lt = 0;
    int stk_tp = 0;
    pop_lit_stk(b, &stk_lt, &stk_tp);
    if (stk_tp == STK_EMPTY) {
        bib_print_ln(b, "Empty literal");
    } else {
        print_lit(b, stk_lt, stk_tp);
    }
}

/* [315] */
static void pop_whole_stack(Bib *b) {
    while (b->lit_stk_ptr > 0) {
        pop_top_and_print(b);
    }
}

/* [316] */
void bib_init_command_execution(Bib *b) {
    b->lit_stk_ptr = 0;
    b->cmd_str_ptr = b->str_ptr;
}

/* [317] */
void bib_check_command_execution(Bib *b) {
    if (b->lit_stk_ptr != 0) {
        bib_print(b, "ptr=");
        bib_print_int(b, b->lit_stk_ptr);
        bib_print_ln(b, ", stack=");
        pop_whole_stack(b);
        bst_ex_warn(b, "---the literal stack isn't empty");
    }
    if (b->cmd_str_ptr != b->str_ptr) {
        bib_confusion(b, "Nonempty empty string stack");
    }
}

/* [318] */
static void add_pool_buf_and_push(Bib *b) {
    bib_str_room(b, b->ex_buf_length);
    b->ex_buf_ptr = 0;
    while (b->ex_buf_ptr < b->ex_buf_length) {
        bib_append_char(b, b->ex_buf[b->ex_buf_ptr]);
        b->ex_buf_ptr += 1;
    }
    push_lit_stk(b, bib_make_string(b), STK_STR);
}

/* [319] */
static void append_ex_buf_char(Bib *b, int code) {
    b->ex_buf[b->ex_buf_ptr] = (uint8_t)code;
    b->ex_buf_ptr += 1;
}

static void append_ex_buf_char_and_check(Bib *b, int code) {
    if (b->ex_buf_ptr == b->buf_size) {
        bib_buffer_overflow(b);
    }
    append_ex_buf_char(b, code);
}

/* [320] with bibtex.ch: the buffer grows (once, as there) */
static void add_buf_pool(Bib *b, int p_str) {
    b->p_ptr1 = b->str_start[p_str];
    b->p_ptr2 = b->str_start[p_str + 1];
    while (b->ex_buf_length + (b->p_ptr2 - b->p_ptr1) > b->buf_size) {
        bib_buffer_overflow(b);
    }
    b->ex_buf_ptr = b->ex_buf_length;
    while (b->p_ptr1 < b->p_ptr2) {
        append_ex_buf_char(b, b->str_pool[b->p_ptr1]);
        b->p_ptr1 += 1;
    }
    b->ex_buf_length = b->ex_buf_ptr;
}

/* ---- the .bbl output [321]-[324] ---- */

void bib_output_bbl_line(Bib *b) {
    if (b->out_buf_length != 0) {
        while (b->out_buf_length > 0) {
            if (b->lex_class[b->out_buf[b->out_buf_length - 1]] != WHITE_SPACE) {
                break;
            }
            b->out_buf_length -= 1;
        }
        if (b->out_buf_length == 0) {
            return;
        }
        strbuf_append_bytes(&b->result->bbl, b->out_buf, (size_t)b->out_buf_length);
    }
    strbuf_append_bytes(&b->result->bbl, (const uint8_t *)"\n", 1);
    b->bbl_line_num += 1;
    b->out_buf_length = 0;
}

static void add_out_pool(Bib *b, int p_str) {
    b->p_ptr1 = b->str_start[p_str];
    b->p_ptr2 = b->str_start[p_str + 1];
    while (b->out_buf_length + (b->p_ptr2 - b->p_ptr1) > b->buf_size) {
        bib_buffer_overflow(b);
    }
    b->out_buf_ptr = b->out_buf_length;
    while (b->p_ptr1 < b->p_ptr2) {
        b->out_buf[b->out_buf_ptr] = b->str_pool[b->p_ptr1];
        b->p_ptr1 += 1;
        b->out_buf_ptr += 1;
    }
    b->out_buf_length = b->out_buf_ptr;
    int max_print_line = b->config->max_print_line;
    bool unbreakable_tail = false;
    while (b->out_buf_length > max_print_line && !unbreakable_tail) {
        /* [323] */
        int end_ptr = b->out_buf_length;
        b->out_buf_ptr = max_print_line;
        bool break_pt_found = false;
        while (b->lex_class[b->out_buf[b->out_buf_ptr]] != WHITE_SPACE && b->out_buf_ptr >= MIN_PRINT_LINE) {
            b->out_buf_ptr -= 1;
        }
        if (b->out_buf_ptr == MIN_PRINT_LINE - 1) {
            /* [324] */
            b->out_buf_ptr = max_print_line + 1;
            while (b->out_buf_ptr < end_ptr) {
                if (b->lex_class[b->out_buf[b->out_buf_ptr]] == WHITE_SPACE) {
                    break;
                }
                b->out_buf_ptr += 1;
            }
            if (b->out_buf_ptr == end_ptr) {
                unbreakable_tail = true;
            } else {
                break_pt_found = true;
                while (b->out_buf_ptr + 1 < end_ptr) {
                    if (b->lex_class[b->out_buf[b->out_buf_ptr + 1]] != WHITE_SPACE) {
                        break;
                    }
                    b->out_buf_ptr += 1;
                }
            }
        } else {
            break_pt_found = true;
        }
        if (break_pt_found) {
            b->out_buf_length = b->out_buf_ptr;
            int break_ptr = b->out_buf_length + 1;
            bib_output_bbl_line(b);
            b->out_buf[0] = ' ';
            b->out_buf[1] = ' ';
            b->out_buf_ptr = 2;
            b->tmp_ptr = break_ptr;
            while (b->tmp_ptr < end_ptr) {
                b->out_buf[b->out_buf_ptr] = b->out_buf[b->tmp_ptr];
                b->out_buf_ptr += 1;
                b->tmp_ptr += 1;
            }
            b->out_buf_length = end_ptr - break_ptr + 2;
        }
    }
}

/* ---- the built-in functions [345]-[454] ---- */

static void pop1(Bib *b) {
    pop_lit_stk(b, &b->pop_lit1, &b->pop_typ1);
}

static void pop2(Bib *b) {
    pop_lit_stk(b, &b->pop_lit1, &b->pop_typ1);
    pop_lit_stk(b, &b->pop_lit2, &b->pop_typ2);
}

static void pop3(Bib *b) {
    pop_lit_stk(b, &b->pop_lit1, &b->pop_typ1);
    pop_lit_stk(b, &b->pop_lit2, &b->pop_typ2);
    pop_lit_stk(b, &b->pop_lit3, &b->pop_typ3);
}

/* [345] */
static void x_equals(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != b->pop_typ2) {
        if (b->pop_typ1 != STK_EMPTY && b->pop_typ2 != STK_EMPTY) {
            bib_print_stk_lit(b, b->pop_lit1, b->pop_typ1);
            bib_print(b, ", ");
            bib_print_stk_lit(b, b->pop_lit2, b->pop_typ2);
            bib_print_newline(b);
            bst_ex_warn(b, "---they aren't the same literal types");
        }
        push_lit_stk(b, 0, STK_INT);
    } else if (b->pop_typ1 != STK_INT && b->pop_typ1 != STK_STR) {
        if (b->pop_typ1 != STK_EMPTY) {
            bib_print_stk_lit(b, b->pop_lit1, b->pop_typ1);
            bst_ex_warn(b, ", not an integer or a string,");
        }
        push_lit_stk(b, 0, STK_INT);
    } else if (b->pop_typ1 == STK_INT) {
        if (b->pop_lit2 == b->pop_lit1) {
            push_lit_stk(b, 1, STK_INT);
        } else {
            push_lit_stk(b, 0, STK_INT);
        }
    } else if (bib_str_eq_str(b, b->pop_lit2, b->pop_lit1)) {
        push_lit_stk(b, 1, STK_INT);
    } else {
        push_lit_stk(b, 0, STK_INT);
    }
}

/* [346]-[349]: the two integer arguments are checked the same way; false after the error (0 pushed) */
static bool two_ints(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
        push_lit_stk(b, 0, STK_INT);
        return false;
    }
    if (b->pop_typ2 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_INT);
        push_lit_stk(b, 0, STK_INT);
        return false;
    }
    return true;
}

static void x_greater_than(Bib *b) {
    if (!two_ints(b)) {
        return;
    }
    if (b->pop_lit2 > b->pop_lit1) {
        push_lit_stk(b, 1, STK_INT);
    } else {
        push_lit_stk(b, 0, STK_INT);
    }
}

static void x_less_than(Bib *b) {
    if (!two_ints(b)) {
        return;
    }
    if (b->pop_lit2 < b->pop_lit1) {
        push_lit_stk(b, 1, STK_INT);
    } else {
        push_lit_stk(b, 0, STK_INT);
    }
}

static void x_plus(Bib *b) {
    if (!two_ints(b)) {
        return;
    }
    push_lit_stk(b, wrap_add(b->pop_lit2, b->pop_lit1), STK_INT);
}

static void x_minus(Bib *b) {
    if (!two_ints(b)) {
        return;
    }
    push_lit_stk(b, wrap_sub(b->pop_lit2, b->pop_lit1), STK_INT);
}

static void append_pool_str(Bib *b, int s) {
    b->sp_ptr = b->str_start[s];
    b->sp_end = b->str_start[s + 1];
    while (b->sp_ptr < b->sp_end) {
        bib_append_char(b, b->str_pool[b->sp_ptr]);
        b->sp_ptr += 1;
    }
}

/* [350]-[353] */
static void x_concatenate(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ2 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    int lit1 = b->pop_lit1;
    int lit2 = b->pop_lit2;
    if (lit2 >= b->cmd_str_ptr) {
        if (lit1 >= b->cmd_str_ptr) {
            b->str_start[lit1] = b->str_start[lit1 + 1];
            bib_unflush_string(b);
            b->lit_stk_ptr += 1;
        } else if (bib_length(b, lit2) == 0) {
            push_lit_stk(b, lit1, STK_STR);
        } else {
            b->pool_ptr = b->str_start[lit2 + 1];
            bib_str_room(b, bib_length(b, lit1));
            append_pool_str(b, lit1);
            push_lit_stk(b, bib_make_string(b), STK_STR);
        }
        return;
    }
    /* [352] */
    if (lit1 >= b->cmd_str_ptr) {
        if (bib_length(b, lit2) == 0) {
            bib_unflush_string(b);
            b->lit_stack[b->lit_stk_ptr] = lit1;
            b->lit_stk_ptr += 1;
        } else if (bib_length(b, lit1) == 0) {
            b->lit_stk_ptr += 1;
        } else {
            b->sp_length = bib_length(b, lit1);
            b->sp2_length = bib_length(b, lit2);
            bib_str_room(b, b->sp_length + b->sp2_length);
            b->sp_ptr = b->str_start[lit1 + 1];
            b->sp_end = b->str_start[lit1];
            b->sp_xptr1 = b->sp_ptr + b->sp2_length;
            while (b->sp_ptr > b->sp_end) {
                b->sp_ptr -= 1;
                b->sp_xptr1 -= 1;
                b->str_pool[b->sp_xptr1] = b->str_pool[b->sp_ptr];
            }
            append_pool_str(b, lit2);
            b->pool_ptr = b->pool_ptr + b->sp_length;
            push_lit_stk(b, bib_make_string(b), STK_STR);
        }
        return;
    }
    /* [353] */
    if (bib_length(b, lit1) == 0) {
        b->lit_stk_ptr += 1;
    } else if (bib_length(b, lit2) == 0) {
        push_lit_stk(b, lit1, STK_STR);
    } else {
        bib_str_room(b, bib_length(b, lit1) + bib_length(b, lit2));
        append_pool_str(b, lit2);
        append_pool_str(b, lit1);
        push_lit_stk(b, bib_make_string(b), STK_STR);
    }
}

/* [356] */
static void bst_string_size_exceeded(Bib *b, int size, const char *what) {
    bib_print(b, "Warning--you've exceeded ");
    bib_print_int(b, size);
    bib_print(b, what);
    bib_print(b, "-string-size,");
    bst_mild_ex_warn_print(b);
    bib_print_ln(b, "*Please notify the bibstyle designer*");
}

/* [354]-[359] */
static void x_gets(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_FN) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_FN);
        return;
    }
    int fn_class = b->fn_type[b->pop_lit1];
    if (!b->mess_with_entries && (fn_class == STR_ENTRY_VAR || fn_class == INT_ENTRY_VAR)) {
        bst_cant_mess_with_entries_print(b);
        return;
    }
    switch (fn_class) {
    case INT_ENTRY_VAR:
        if (b->pop_typ2 != STK_INT) {
            print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_INT);
        } else {
            b->entry_ints[b->cite_ptr * b->num_ent_ints + b->ilk_info[b->pop_lit1]] = b->pop_lit2;
        }
        break;
    case STR_ENTRY_VAR: {
        if (b->pop_typ2 != STK_STR) {
            print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_STR);
            break;
        }
        b->str_ent_ptr = b->cite_ptr * b->num_ent_strs + b->ilk_info[b->pop_lit1];
        b->ent_chr_ptr = 0;
        b->sp_ptr = b->str_start[b->pop_lit2];
        b->sp_xptr1 = b->str_start[b->pop_lit2 + 1];
        if (b->sp_xptr1 - b->sp_ptr > b->ent_str_size) {
            bst_string_size_exceeded(b, b->ent_str_size, ", the entry");
            b->sp_xptr1 = b->sp_ptr + b->ent_str_size;
        }
        uint8_t *dest = entry_str(b, b->str_ent_ptr);
        while (b->sp_ptr < b->sp_xptr1) {
            dest[b->ent_chr_ptr] = b->str_pool[b->sp_ptr];
            b->ent_chr_ptr += 1;
            b->sp_ptr += 1;
        }
        dest[b->ent_chr_ptr] = END_OF_STRING;
        break;
    }
    case INT_GLOBAL_VAR:
        if (b->pop_typ2 != STK_INT) {
            print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_INT);
        } else {
            b->ilk_info[b->pop_lit1] = b->pop_lit2;
        }
        break;
    case STR_GLOBAL_VAR: {
        if (b->pop_typ2 != STK_STR) {
            print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_STR);
            break;
        }
        b->str_glb_ptr = b->ilk_info[b->pop_lit1];
        if (b->pop_lit2 < b->cmd_str_ptr) {
            b->glb_str_ptr[b->str_glb_ptr] = b->pop_lit2;
            break;
        }
        b->glb_str_ptr[b->str_glb_ptr] = 0;
        b->glob_chr_ptr = 0;
        b->sp_ptr = b->str_start[b->pop_lit2];
        b->sp_end = b->str_start[b->pop_lit2 + 1];
        if (b->sp_end - b->sp_ptr > b->glob_str_size) {
            bst_string_size_exceeded(b, b->glob_str_size, ", the global");
            b->sp_end = b->sp_ptr + b->glob_str_size;
        }
        StrBuf *dest = &b->global_strs[b->str_glb_ptr];
        dest->length = 0;
        strbuf_append_bytes(dest, b->str_pool + b->sp_ptr, (size_t)(b->sp_end - b->sp_ptr));
        b->glob_chr_ptr = b->sp_end - b->sp_ptr;
        b->sp_ptr = b->sp_end;
        b->glb_str_end[b->str_glb_ptr] = b->glob_chr_ptr;
        break;
    }
    case BUILT_IN:
    case WIZ_DEFINED:
    case INT_LITERAL:
    case STR_LITERAL:
    case FIELD:
        bib_print(b, "You can't assign to type ");
        bib_print_fn_class(b, b->pop_lit1);
        bst_ex_warn(b, ", a nonvariable function class");
        break;
    default:
        bib_confusion(b, "Unknown function class");
    }
}

/* [360]-[362] */
static void x_add_period(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (bib_length(b, b->pop_lit1) == 0) {
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->sp_ptr = b->str_start[b->pop_lit1 + 1];
    b->sp_end = b->str_start[b->pop_lit1];
    while (b->sp_ptr > b->sp_end) {
        b->sp_ptr -= 1;
        if (b->str_pool[b->sp_ptr] != '}') {
            break;
        }
    }
    int last_char = b->str_pool[b->sp_ptr];
    if (last_char == '.' || last_char == '?' || last_char == '!') {
        repush_string(b);
        return;
    }
    if (b->pop_lit1 < b->cmd_str_ptr) {
        bib_str_room(b, bib_length(b, b->pop_lit1) + 1);
        append_pool_str(b, b->pop_lit1);
    } else {
        b->pool_ptr = b->str_start[b->pop_lit1 + 1];
        bib_str_room(b, 1);
    }
    bib_append_char(b, '.');
    push_lit_stk(b, bib_make_string(b), STK_STR);
}

/* [367]-[369] */
static void braces_unbalanced_complaint(Bib *b, int pop_lit_var) {
    bib_print(b, "Warning--\"");
    bib_print_pool_str(b, pop_lit_var);
    bst_mild_ex_warn(b, "\" isn't a brace-balanced string");
}

static void decr_brace_level(Bib *b, int pop_lit_var) {
    if (b->brace_level == 0) {
        braces_unbalanced_complaint(b, pop_lit_var);
    } else {
        b->brace_level -= 1;
    }
}

static void check_brace_level(Bib *b, int pop_lit_var) {
    if (b->brace_level > 0) {
        braces_unbalanced_complaint(b, pop_lit_var);
    }
}

static _Noreturn void case_conversion_confusion(Bib *b) {
    bib_confusion(b, "Unknown type of case conversion");
}

/* [372], [374] */
static void convert_accented_character(Bib *b) {
    int code = b->ilk_info[b->control_seq_loc];
    switch (b->conversion_type) {
    case TITLE_LOWERS:
    case ALL_LOWERS:
        if (code == N_L_UPPER || code == N_O_UPPER || code == N_OE_UPPER || code == N_AE_UPPER || code == N_AA_UPPER) {
            bib_lower_case(b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr);
        }
        break;
    case ALL_UPPERS:
        if (code == N_L || code == N_O || code == N_OE || code == N_AE || code == N_AA) {
            bib_upper_case(b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr);
        } else if (code == N_I || code == N_J || code == N_SS) {
            /* [374] */
            bib_upper_case(b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr);
            while (b->ex_buf_xptr < b->ex_buf_ptr) {
                b->ex_buf[b->ex_buf_xptr - 1] = b->ex_buf[b->ex_buf_xptr];
                b->ex_buf_xptr += 1;
            }
            b->ex_buf_xptr -= 1;
            while (b->ex_buf_ptr < b->ex_buf_length && b->lex_class[b->ex_buf[b->ex_buf_ptr]] == WHITE_SPACE) {
                b->ex_buf_ptr += 1;
            }
            b->tmp_ptr = b->ex_buf_ptr;
            while (b->tmp_ptr < b->ex_buf_length) {
                b->ex_buf[b->tmp_ptr - (b->ex_buf_ptr - b->ex_buf_xptr)] = b->ex_buf[b->tmp_ptr];
                b->tmp_ptr += 1;
            }
            b->ex_buf_length = b->tmp_ptr - (b->ex_buf_ptr - b->ex_buf_xptr);
            b->ex_buf_ptr = b->ex_buf_xptr;
        }
        break;
    case BAD_CONVERSION:
        break;
    default:
        case_conversion_confusion(b);
    }
}

/* [371], [375] */
static void convert_special_character(Bib *b) {
    b->ex_buf_ptr += 1;
    while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0) {
        b->ex_buf_ptr += 1;
        b->ex_buf_xptr = b->ex_buf_ptr;
        while (b->ex_buf_ptr < b->ex_buf_length && b->lex_class[b->ex_buf[b->ex_buf_ptr]] == ALPHA) {
            b->ex_buf_ptr += 1;
        }
        b->control_seq_loc = bib_str_lookup(b, b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr, CONTROL_SEQ_ILK, false);
        if (b->hash_found) {
            convert_accented_character(b);
        }
        b->ex_buf_xptr = b->ex_buf_ptr;
        while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0 && b->ex_buf[b->ex_buf_ptr] != '\\') {
            if (b->ex_buf[b->ex_buf_ptr] == '}') {
                b->brace_level -= 1;
            } else if (b->ex_buf[b->ex_buf_ptr] == '{') {
                b->brace_level += 1;
            }
            b->ex_buf_ptr += 1;
        }
        switch (b->conversion_type) {
        case TITLE_LOWERS:
        case ALL_LOWERS:
            bib_lower_case(b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr);
            break;
        case ALL_UPPERS:
            bib_upper_case(b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr);
            break;
        case BAD_CONVERSION:
            break;
        default:
            case_conversion_confusion(b);
        }
    }
    b->ex_buf_ptr -= 1;
}

/* Whether the character before ex_buf_ptr is white space (false at the start: the Pascal tests check ex_buf_ptr = 0 first). */
static bool white_before(const Bib *b) {
    if (b->ex_buf_ptr == 0) {
        return false;
    }
    return b->lex_class[b->ex_buf[b->ex_buf_ptr - 1]] == WHITE_SPACE;
}

/* [364]-[376] */
static void x_change_case(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ2 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    /* [366] */
    switch (b->str_pool[b->str_start[b->pop_lit1]]) {
    case 't':
    case 'T':
        b->conversion_type = TITLE_LOWERS;
        break;
    case 'l':
    case 'L':
        b->conversion_type = ALL_LOWERS;
        break;
    case 'u':
    case 'U':
        b->conversion_type = ALL_UPPERS;
        break;
    default:
        b->conversion_type = BAD_CONVERSION;
        break;
    }
    if (bib_length(b, b->pop_lit1) != 1 || b->conversion_type == BAD_CONVERSION) {
        b->conversion_type = BAD_CONVERSION;
        bib_print_pool_str(b, b->pop_lit1);
        bst_ex_warn(b, " is an illegal case-conversion string");
    }
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit2);
    /* [370] */
    b->brace_level = 0;
    b->ex_buf_ptr = 0;
    while (b->ex_buf_ptr < b->ex_buf_length) {
        int c = b->ex_buf[b->ex_buf_ptr];
        if (c == '{') {
            b->brace_level += 1;
            bool special = true;
            if (b->brace_level != 1) {
                special = false;
            } else if (b->ex_buf_ptr + 4 > b->ex_buf_length) {
                special = false;
            } else if (b->ex_buf[b->ex_buf_ptr + 1] != '\\') {
                special = false;
            } else if (b->conversion_type == TITLE_LOWERS) {
                if (b->ex_buf_ptr == 0) {
                    special = false;
                } else if (b->prev_colon && white_before(b)) {
                    special = false;
                }
            }
            if (special) {
                convert_special_character(b);
            }
            b->prev_colon = false;
        } else if (c == '}') {
            decr_brace_level(b, b->pop_lit2);
            b->prev_colon = false;
        } else if (b->brace_level == 0) {
            /* [376] */
            switch (b->conversion_type) {
            case TITLE_LOWERS:
                if (b->ex_buf_ptr == 0) {
                    /* the first character keeps its case */
                } else if (b->prev_colon && white_before(b)) {
                    /* the first character after a colon and white space keeps its case */
                } else {
                    bib_lower_case(b->ex_buf, b->ex_buf_ptr, 1);
                }
                if (b->ex_buf[b->ex_buf_ptr] == ':') {
                    b->prev_colon = true;
                } else if (b->lex_class[b->ex_buf[b->ex_buf_ptr]] != WHITE_SPACE) {
                    b->prev_colon = false;
                }
                break;
            case ALL_LOWERS:
                bib_lower_case(b->ex_buf, b->ex_buf_ptr, 1);
                break;
            case ALL_UPPERS:
                bib_upper_case(b->ex_buf, b->ex_buf_ptr, 1);
                break;
            case BAD_CONVERSION:
                break;
            default:
                case_conversion_confusion(b);
            }
        }
        b->ex_buf_ptr += 1;
    }
    check_brace_level(b, b->pop_lit2);
    add_pool_buf_and_push(b);
}

/* [377] */
static void x_chr_to_int(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, 0, STK_INT);
    } else if (bib_length(b, b->pop_lit1) != 1) {
        bib_print(b, "\"");
        bib_print_pool_str(b, b->pop_lit1);
        bst_ex_warn(b, "\" isn't a single character");
        push_lit_stk(b, 0, STK_INT);
    } else {
        push_lit_stk(b, b->str_pool[b->str_start[b->pop_lit1]], STK_INT);
    }
}

/* [378] */
static void x_cite(Bib *b) {
    if (!b->mess_with_entries) {
        bst_cant_mess_with_entries_print(b);
    } else {
        push_lit_stk(b, cur_cite_str(b), STK_STR);
    }
}

/* [379] */
static void x_duplicate(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        push_lit_stk(b, b->pop_lit1, b->pop_typ1);
        push_lit_stk(b, b->pop_lit1, b->pop_typ1);
        return;
    }
    repush_string(b);
    if (b->pop_lit1 < b->cmd_str_ptr) {
        push_lit_stk(b, b->pop_lit1, b->pop_typ1);
    } else {
        bib_str_room(b, bib_length(b, b->pop_lit1));
        append_pool_str(b, b->pop_lit1);
        push_lit_stk(b, bib_make_string(b), STK_STR);
    }
}

/* [380], [381] */
static void x_empty(Bib *b) {
    pop1(b);
    switch (b->pop_typ1) {
    case STK_STR:
        b->sp_ptr = b->str_start[b->pop_lit1];
        b->sp_end = b->str_start[b->pop_lit1 + 1];
        while (b->sp_ptr < b->sp_end) {
            if (b->lex_class[b->str_pool[b->sp_ptr]] != WHITE_SPACE) {
                push_lit_stk(b, 0, STK_INT);
                return;
            }
            b->sp_ptr += 1;
        }
        push_lit_stk(b, 1, STK_INT);
        break;
    case STK_FIELD_MISSING:
        push_lit_stk(b, 1, STK_INT);
        break;
    case STK_EMPTY:
        push_lit_stk(b, 0, STK_INT);
        break;
    case STK_INT:
    case STK_FN:
        bib_print_stk_lit(b, b->pop_lit1, b->pop_typ1);
        bst_ex_warn(b, ", not a string or missing field,");
        push_lit_stk(b, 0, STK_INT);
        break;
    default:
        bib_print_stk_lit(b, b->pop_lit1, b->pop_typ1);
        bst_ex_warn(b, ", not a string or missing field,");
        push_lit_stk(b, 0, STK_INT);
        break;
    }
}

/* [384]-[386] */
static void name_scan_for_and(Bib *b, int pop_lit_var) {
    b->brace_level = 0;
    b->preceding_white = false;
    b->and_found = false;
    while (!b->and_found && b->ex_buf_ptr < b->ex_buf_length) {
        int c = b->ex_buf[b->ex_buf_ptr];
        if (c == 'a' || c == 'A') {
            b->ex_buf_ptr += 1;
            if (b->preceding_white) {
                /* [386] */
                if (b->ex_buf_ptr <= b->ex_buf_length - 3) {
                    int c1 = b->ex_buf[b->ex_buf_ptr];
                    int c2 = b->ex_buf[b->ex_buf_ptr + 1];
                    int c3 = b->ex_buf[b->ex_buf_ptr + 2];
                    if ((c1 == 'n' || c1 == 'N') && (c2 == 'd' || c2 == 'D') && b->lex_class[c3] == WHITE_SPACE) {
                        b->ex_buf_ptr += 2;
                        b->and_found = true;
                    }
                }
            }
            b->preceding_white = false;
        } else if (c == '{') {
            b->brace_level += 1;
            b->ex_buf_ptr += 1;
            /* [385] */
            while (b->brace_level > 0 && b->ex_buf_ptr < b->ex_buf_length) {
                if (b->ex_buf[b->ex_buf_ptr] == '}') {
                    b->brace_level -= 1;
                } else if (b->ex_buf[b->ex_buf_ptr] == '{') {
                    b->brace_level += 1;
                }
                b->ex_buf_ptr += 1;
            }
            b->preceding_white = false;
        } else if (c == '}') {
            decr_brace_level(b, pop_lit_var);
            b->ex_buf_ptr += 1;
            b->preceding_white = false;
        } else if (b->lex_class[c] == WHITE_SPACE) {
            b->ex_buf_ptr += 1;
            b->preceding_white = true;
        } else {
            b->ex_buf_ptr += 1;
            b->preceding_white = false;
        }
    }
    check_brace_level(b, pop_lit_var);
}

/* [397]-[400] */
static bool von_token_found(Bib *b) {
    uint8_t *name_buf = b->sv_buffer;
    b->nm_brace_level = 0;
    while (b->name_bf_ptr < b->name_bf_xptr) {
        int c = name_buf[b->name_bf_ptr];
        if (c >= 'A' && c <= 'Z') {
            return false;
        }
        if (c >= 'a' && c <= 'z') {
            return true;
        }
        if (c != '{') {
            b->name_bf_ptr += 1;
            continue;
        }
        b->nm_brace_level += 1;
        b->name_bf_ptr += 1;
        if (b->name_bf_ptr + 2 < b->name_bf_xptr && name_buf[b->name_bf_ptr] == '\\') {
            /* [398] */
            b->name_bf_ptr += 1;
            b->name_bf_yptr = b->name_bf_ptr;
            while (b->name_bf_ptr < b->name_bf_xptr && b->lex_class[name_buf[b->name_bf_ptr]] == ALPHA) {
                b->name_bf_ptr += 1;
            }
            b->control_seq_loc = bib_str_lookup(b, name_buf, b->name_bf_yptr, b->name_bf_ptr - b->name_bf_yptr, CONTROL_SEQ_ILK, false);
            if (b->hash_found) {
                /* [399] */
                switch (b->ilk_info[b->control_seq_loc]) {
                case N_OE_UPPER:
                case N_AE_UPPER:
                case N_AA_UPPER:
                case N_O_UPPER:
                case N_L_UPPER:
                    return false;
                case N_I:
                case N_J:
                case N_OE:
                case N_AE:
                case N_AA:
                case N_O:
                case N_L:
                case N_SS:
                    return true;
                default:
                    bib_confusion(b, "Control-sequence hash error");
                }
            }
            while (b->name_bf_ptr < b->name_bf_xptr && b->nm_brace_level > 0) {
                int d = name_buf[b->name_bf_ptr];
                if (d >= 'A' && d <= 'Z') {
                    return false;
                }
                if (d >= 'a' && d <= 'z') {
                    return true;
                }
                if (d == '}') {
                    b->nm_brace_level -= 1;
                } else if (d == '{') {
                    b->nm_brace_level += 1;
                }
                b->name_bf_ptr += 1;
            }
            return false;
        }
        /* [400] */
        while (b->nm_brace_level > 0 && b->name_bf_ptr < b->name_bf_xptr) {
            if (name_buf[b->name_bf_ptr] == '}') {
                b->nm_brace_level -= 1;
            } else if (name_buf[b->name_bf_ptr] == '{') {
                b->nm_brace_level += 1;
            }
            b->name_bf_ptr += 1;
        }
    }
    return false;
}

/* [401] */
static void von_name_ends_and_last_name_starts_stuff(Bib *b) {
    b->von_end = b->last_end - 1;
    while (b->von_end > b->von_start) {
        b->name_bf_ptr = b->name_tok[b->von_end - 1];
        b->name_bf_xptr = b->name_tok[b->von_end];
        if (von_token_found(b)) {
            return;
        }
        b->von_end -= 1;
    }
}

/* [404] */
static void skip_stuff_at_sp_brace_level_greater_than_one(Bib *b) {
    while (b->sp_brace_level > 1 && b->sp_ptr < b->sp_end) {
        if (b->str_pool[b->sp_ptr] == '}') {
            b->sp_brace_level -= 1;
        } else if (b->str_pool[b->sp_ptr] == '{') {
            b->sp_brace_level += 1;
        }
        b->sp_ptr += 1;
    }
}

/* [406] */
static void brace_lvl_one_letters_complaint(Bib *b) {
    bib_print(b, "The format string \"");
    bib_print_pool_str(b, b->pop_lit1);
    bst_ex_warn(b, "\" has an illegal brace-level-1 letter");
}

/* [418] */
static bool enough_text_chars(Bib *b, int enough_chars) {
    b->num_text_chars = 0;
    b->ex_buf_yptr = b->ex_buf_xptr;
    while (b->ex_buf_yptr < b->ex_buf_ptr && b->num_text_chars < enough_chars) {
        b->ex_buf_yptr += 1;
        if (b->ex_buf[b->ex_buf_yptr - 1] == '{') {
            b->brace_level += 1;
            if (b->brace_level == 1 && b->ex_buf_yptr < b->ex_buf_ptr && b->ex_buf[b->ex_buf_yptr] == '\\') {
                b->ex_buf_yptr += 1;
                while (b->ex_buf_yptr < b->ex_buf_ptr && b->brace_level > 0) {
                    if (b->ex_buf[b->ex_buf_yptr] == '}') {
                        b->brace_level -= 1;
                    } else if (b->ex_buf[b->ex_buf_yptr] == '{') {
                        b->brace_level += 1;
                    }
                    b->ex_buf_yptr += 1;
                }
            }
        } else if (b->ex_buf[b->ex_buf_yptr - 1] == '}') {
            b->brace_level -= 1;
        }
        b->num_text_chars += 1;
    }
    return b->num_text_chars >= enough_chars;
}

/* [413]-[417] */
static void finally_output_the_name_tokens(Bib *b) {
    uint8_t *name_buf = b->sv_buffer;
    while (b->cur_token < b->last_token) {
        b->name_bf_ptr = b->name_tok[b->cur_token];
        b->name_bf_xptr = b->name_tok[b->cur_token + 1];
        if (b->double_letter) {
            /* [414] */
            while (b->ex_buf_length + (b->name_bf_xptr - b->name_bf_ptr) > b->buf_size) {
                bib_buffer_overflow(b);
                name_buf = b->sv_buffer;
            }
            while (b->name_bf_ptr < b->name_bf_xptr) {
                append_ex_buf_char(b, name_buf[b->name_bf_ptr]);
                b->name_bf_ptr += 1;
            }
        } else {
            /* [415], [416] */
            while (b->name_bf_ptr < b->name_bf_xptr) {
                if (b->lex_class[name_buf[b->name_bf_ptr]] == ALPHA) {
                    append_ex_buf_char_and_check(b, name_buf[b->name_bf_ptr]);
                    break;
                }
                if (name_buf[b->name_bf_ptr] == '{' && b->name_bf_ptr + 1 < b->name_bf_xptr && name_buf[b->name_bf_ptr + 1] == '\\') {
                    if (b->ex_buf_ptr + 2 > b->buf_size) {
                        bib_buffer_overflow(b);
                        name_buf = b->sv_buffer;
                    }
                    append_ex_buf_char(b, '{');
                    append_ex_buf_char(b, '\\');
                    b->name_bf_ptr += 2;
                    b->nm_brace_level = 1;
                    while (b->name_bf_ptr < b->name_bf_xptr && b->nm_brace_level > 0) {
                        if (name_buf[b->name_bf_ptr] == '}') {
                            b->nm_brace_level -= 1;
                        } else if (name_buf[b->name_bf_ptr] == '{') {
                            b->nm_brace_level += 1;
                        }
                        append_ex_buf_char_and_check(b, name_buf[b->name_bf_ptr]);
                        name_buf = b->sv_buffer;
                        b->name_bf_ptr += 1;
                    }
                    break;
                }
                b->name_bf_ptr += 1;
            }
            name_buf = b->sv_buffer;
        }
        b->cur_token += 1;
        if (b->cur_token < b->last_token) {
            /* [417] */
            if (b->use_default) {
                if (!b->double_letter) {
                    append_ex_buf_char_and_check(b, '.');
                }
                int sep = b->name_sep_char[b->cur_token];
                if (b->lex_class[sep] == SEP_CHAR) {
                    append_ex_buf_char_and_check(b, sep);
                } else if (b->cur_token == b->last_token - 1 || !enough_text_chars(b, LONG_TOKEN)) {
                    append_ex_buf_char_and_check(b, '~');
                } else {
                    append_ex_buf_char_and_check(b, ' ');
                }
            } else {
                while (b->ex_buf_length + (b->sp_xptr2 - b->sp_xptr1) > b->buf_size) {
                    bib_buffer_overflow(b);
                }
                b->sp_ptr = b->sp_xptr1;
                while (b->sp_ptr < b->sp_xptr2) {
                    append_ex_buf_char(b, b->str_pool[b->sp_ptr]);
                    b->sp_ptr += 1;
                }
            }
            name_buf = b->sv_buffer;
        }
    }
}

/* [411], [412], [419] */
static void finally_format_this_part(Bib *b) {
    b->ex_buf_xptr = b->ex_buf_ptr;
    b->sp_ptr = b->sp_xptr1;
    b->sp_brace_level = 1;
    while (b->sp_brace_level > 0) {
        int c = b->str_pool[b->sp_ptr];
        if (b->lex_class[c] == ALPHA && b->sp_brace_level == 1) {
            b->sp_ptr += 1;
            /* [412] */
            if (b->double_letter) {
                b->sp_ptr += 1;
            }
            b->use_default = true;
            b->sp_xptr2 = b->sp_ptr;
            if (b->str_pool[b->sp_ptr] == '{') {
                b->use_default = false;
                b->sp_brace_level += 1;
                b->sp_ptr += 1;
                b->sp_xptr1 = b->sp_ptr;
                skip_stuff_at_sp_brace_level_greater_than_one(b);
                b->sp_xptr2 = b->sp_ptr - 1;
            }
            finally_output_the_name_tokens(b);
            if (!b->use_default) {
                b->sp_ptr = b->sp_xptr2 + 1;
            }
        } else if (c == '}') {
            b->sp_brace_level -= 1;
            b->sp_ptr += 1;
            if (b->sp_brace_level > 0) {
                append_ex_buf_char_and_check(b, '}');
            }
        } else if (c == '{') {
            b->sp_brace_level += 1;
            b->sp_ptr += 1;
            append_ex_buf_char_and_check(b, '{');
        } else {
            append_ex_buf_char_and_check(b, c);
            b->sp_ptr += 1;
        }
    }
    if (b->ex_buf_ptr > 0 && b->ex_buf[b->ex_buf_ptr - 1] == '~') {
        /* [419] */
        b->ex_buf_ptr -= 1;
        if (b->ex_buf_ptr > 0 && b->ex_buf[b->ex_buf_ptr - 1] == '~') {
            /* not a discretionary tie */
        } else if (!enough_text_chars(b, LONG_NAME)) {
            b->ex_buf_ptr += 1;
        } else {
            append_ex_buf_char(b, ' ');
        }
    }
}

/* [402], [403], [405]-[410] */
static void figure_out_the_formatted_name(Bib *b) {
    b->ex_buf_ptr = 0;
    b->sp_brace_level = 0;
    b->sp_ptr = b->str_start[b->pop_lit1];
    b->sp_end = b->str_start[b->pop_lit1 + 1];
    while (b->sp_ptr < b->sp_end) {
        if (b->str_pool[b->sp_ptr] == '{') {
            b->sp_brace_level += 1;
            b->sp_ptr += 1;
            /* [403] */
            b->sp_xptr1 = b->sp_ptr;
            b->alpha_found = false;
            b->double_letter = false;
            b->end_of_group = false;
            b->to_be_written = true;
            while (!b->end_of_group && b->sp_ptr < b->sp_end) {
                int c = b->str_pool[b->sp_ptr];
                if (b->lex_class[c] == ALPHA) {
                    b->sp_ptr += 1;
                    /* [405] */
                    if (b->alpha_found) {
                        brace_lvl_one_letters_complaint(b);
                        b->to_be_written = false;
                    } else {
                        int next = b->str_pool[b->sp_ptr];
                        switch (b->str_pool[b->sp_ptr - 1]) {
                        case 'f':
                        case 'F':
                            b->cur_token = b->first_start;
                            b->last_token = b->first_end;
                            if (b->cur_token == b->last_token) {
                                b->to_be_written = false;
                            }
                            if (next == 'f' || next == 'F') {
                                b->double_letter = true;
                            }
                            break;
                        case 'v':
                        case 'V':
                            b->cur_token = b->von_start;
                            b->last_token = b->von_end;
                            if (b->cur_token == b->last_token) {
                                b->to_be_written = false;
                            }
                            if (next == 'v' || next == 'V') {
                                b->double_letter = true;
                            }
                            break;
                        case 'l':
                        case 'L':
                            b->cur_token = b->von_end;
                            b->last_token = b->last_end;
                            if (b->cur_token == b->last_token) {
                                b->to_be_written = false;
                            }
                            if (next == 'l' || next == 'L') {
                                b->double_letter = true;
                            }
                            break;
                        case 'j':
                        case 'J':
                            b->cur_token = b->last_end;
                            b->last_token = b->jr_end;
                            if (b->cur_token == b->last_token) {
                                b->to_be_written = false;
                            }
                            if (next == 'j' || next == 'J') {
                                b->double_letter = true;
                            }
                            break;
                        default:
                            brace_lvl_one_letters_complaint(b);
                            b->to_be_written = false;
                            break;
                        }
                        if (b->double_letter) {
                            b->sp_ptr += 1;
                        }
                    }
                    b->alpha_found = true;
                } else if (c == '}') {
                    b->sp_brace_level -= 1;
                    b->sp_ptr += 1;
                    b->end_of_group = true;
                } else if (c == '{') {
                    b->sp_brace_level += 1;
                    b->sp_ptr += 1;
                    skip_stuff_at_sp_brace_level_greater_than_one(b);
                } else {
                    b->sp_ptr += 1;
                }
            }
            if (b->end_of_group && b->to_be_written) {
                finally_format_this_part(b);
            }
        } else if (b->str_pool[b->sp_ptr] == '}') {
            braces_unbalanced_complaint(b, b->pop_lit1);
            b->sp_ptr += 1;
        } else {
            append_ex_buf_char_and_check(b, b->str_pool[b->sp_ptr]);
            b->sp_ptr += 1;
        }
    }
    if (b->sp_brace_level > 0) {
        braces_unbalanced_complaint(b, b->pop_lit1);
    }
    b->ex_buf_length = b->ex_buf_ptr;
}

/* [387]-[394]: the tokens of the name ex_buf[ex_buf_xptr..ex_buf_ptr) into name_buf */
static void copy_name_and_count_commas(Bib *b) {
    /* [388] without the leading-junk loop, which bibtex.ch removes */
    while (b->ex_buf_ptr > b->ex_buf_xptr) {
        int c = b->ex_buf[b->ex_buf_ptr - 1];
        int cls = b->lex_class[c];
        if (cls == WHITE_SPACE || cls == SEP_CHAR) {
            b->ex_buf_ptr -= 1;
        } else if (c == ',') {
            bib_print(b, "Name ");
            bib_print_int(b, b->pop_lit2);
            bib_print(b, " in \"");
            bib_print_pool_str(b, b->pop_lit3);
            bib_print(b, "\" has a comma at the end");
            bib_bst_ex_warn_print(b);
            b->ex_buf_ptr -= 1;
        } else {
            break;
        }
    }
    b->name_bf_ptr = 0;
    b->num_commas = 0;
    b->num_tokens = 0;
    b->token_starting = true;
    while (b->ex_buf_xptr < b->ex_buf_ptr) {
        uint8_t *name_buf = b->sv_buffer;
        int c = b->ex_buf[b->ex_buf_xptr];
        if (c == ',') {
            /* [389] */
            if (b->num_commas == 2) {
                bib_print(b, "Too many commas in name ");
                bib_print_int(b, b->pop_lit2);
                bib_print(b, " of \"");
                bib_print_pool_str(b, b->pop_lit3);
                bib_print(b, "\"");
                bib_bst_ex_warn_print(b);
            } else {
                b->num_commas += 1;
                if (b->num_commas == 1) {
                    b->comma1 = b->num_tokens;
                } else {
                    b->comma2 = b->num_tokens;
                }
                b->name_sep_char[b->num_tokens] = ',';
            }
            b->ex_buf_xptr += 1;
            b->token_starting = true;
        } else if (c == '{') {
            /* [390] */
            b->brace_level += 1;
            if (b->token_starting) {
                b->name_tok[b->num_tokens] = b->name_bf_ptr;
                b->num_tokens += 1;
            }
            name_buf[b->name_bf_ptr] = b->ex_buf[b->ex_buf_xptr];
            b->name_bf_ptr += 1;
            b->ex_buf_xptr += 1;
            while (b->brace_level > 0 && b->ex_buf_xptr < b->ex_buf_ptr) {
                if (b->ex_buf[b->ex_buf_xptr] == '}') {
                    b->brace_level -= 1;
                } else if (b->ex_buf[b->ex_buf_xptr] == '{') {
                    b->brace_level += 1;
                }
                name_buf[b->name_bf_ptr] = b->ex_buf[b->ex_buf_xptr];
                b->name_bf_ptr += 1;
                b->ex_buf_xptr += 1;
            }
            b->token_starting = false;
        } else if (c == '}') {
            /* [391] */
            if (b->token_starting) {
                b->name_tok[b->num_tokens] = b->name_bf_ptr;
                b->num_tokens += 1;
            }
            bib_print(b, "Name ");
            bib_print_int(b, b->pop_lit2);
            bib_print(b, " of \"");
            bib_print_pool_str(b, b->pop_lit3);
            bst_ex_warn(b, "\" isn't brace balanced");
            b->ex_buf_xptr += 1;
            b->token_starting = false;
        } else if (b->lex_class[c] == WHITE_SPACE) {
            /* [392] */
            if (!b->token_starting) {
                b->name_sep_char[b->num_tokens] = ' ';
            }
            b->ex_buf_xptr += 1;
            b->token_starting = true;
        } else if (b->lex_class[c] == SEP_CHAR) {
            /* [393] */
            if (!b->token_starting) {
                b->name_sep_char[b->num_tokens] = (uint8_t)c;
            }
            b->ex_buf_xptr += 1;
            b->token_starting = true;
        } else {
            /* [394] */
            if (b->token_starting) {
                b->name_tok[b->num_tokens] = b->name_bf_ptr;
                b->num_tokens += 1;
            }
            name_buf[b->name_bf_ptr] = (uint8_t)c;
            b->name_bf_ptr += 1;
            b->ex_buf_xptr += 1;
            b->token_starting = false;
        }
    }
    b->name_tok[b->num_tokens] = b->name_bf_ptr;
}

/* [395], [396] */
static void find_the_parts_of_the_name(Bib *b) {
    switch (b->num_commas) {
    case 0: {
        b->first_start = 0;
        b->last_end = b->num_tokens;
        b->jr_end = b->last_end;
        /* [396] */
        b->von_start = 0;
        bool found = false;
        while (b->von_start < b->last_end - 1) {
            b->name_bf_ptr = b->name_tok[b->von_start];
            b->name_bf_xptr = b->name_tok[b->von_start + 1];
            if (von_token_found(b)) {
                von_name_ends_and_last_name_starts_stuff(b);
                found = true;
                break;
            }
            b->von_start += 1;
        }
        if (!found) {
            while (b->von_start > 0) {
                int sep = b->name_sep_char[b->von_start];
                if (b->lex_class[sep] != SEP_CHAR || sep == '~') {
                    break;
                }
                b->von_start -= 1;
            }
            b->von_end = b->von_start;
        }
        b->first_end = b->von_start;
        break;
    }
    case 1:
        b->von_start = 0;
        b->last_end = b->comma1;
        b->jr_end = b->last_end;
        b->first_start = b->jr_end;
        b->first_end = b->num_tokens;
        von_name_ends_and_last_name_starts_stuff(b);
        break;
    case 2:
        b->von_start = 0;
        b->last_end = b->comma1;
        b->jr_end = b->comma2;
        b->first_start = b->jr_end;
        b->first_end = b->num_tokens;
        von_name_ends_and_last_name_starts_stuff(b);
        break;
    default:
        bib_confusion(b, "Illegal number of comma,s");
    }
}

/* [382], [383] */
static void x_format_name(Bib *b) {
    pop3(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ2 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ3 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit3, b->pop_typ3, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit3);
    /* [383] */
    b->ex_buf_ptr = 0;
    b->num_names = 0;
    while (b->num_names < b->pop_lit2 && b->ex_buf_ptr < b->ex_buf_length) {
        b->num_names += 1;
        b->ex_buf_xptr = b->ex_buf_ptr;
        name_scan_for_and(b, b->pop_lit3);
    }
    if (b->ex_buf_ptr < b->ex_buf_length) {
        b->ex_buf_ptr -= 4;
    }
    if (b->num_names < b->pop_lit2) {
        if (b->pop_lit2 == 1) {
            bib_print(b, "There is no name in \"");
        } else {
            bib_print(b, "There aren't ");
            bib_print_int(b, b->pop_lit2);
            bib_print(b, " names in \"");
        }
        bib_print_pool_str(b, b->pop_lit3);
        bst_ex_warn(b, "\"");
    }
    copy_name_and_count_commas(b);
    find_the_parts_of_the_name(b);
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit1);
    figure_out_the_formatted_name(b);
    add_pool_buf_and_push(b);
}

/* [422] */
static void x_int_to_chr(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
    } else if (b->pop_lit1 < 0 || b->pop_lit1 > 127) {
        bib_print_int(b, b->pop_lit1);
        bst_ex_warn(b, " isn't valid ASCII");
        push_lit_stk(b, b->s_null, STK_STR);
    } else {
        bib_str_room(b, 1);
        bib_append_char(b, b->pop_lit1);
        push_lit_stk(b, bib_make_string(b), STK_STR);
    }
}

/* [423] */
static void x_int_to_str(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    int end = 0;
    bib_int_to_ascii(b, b->pop_lit1, 0, &end);
    b->ex_buf_length = end;
    add_pool_buf_and_push(b);
}

/* [424] */
static void x_missing(Bib *b) {
    pop1(b);
    if (!b->mess_with_entries) {
        bst_cant_mess_with_entries_print(b);
    } else if (b->pop_typ1 != STK_STR && b->pop_typ1 != STK_FIELD_MISSING) {
        if (b->pop_typ1 != STK_EMPTY) {
            bib_print_stk_lit(b, b->pop_lit1, b->pop_typ1);
            bst_ex_warn(b, ", not a string or missing field,");
        }
        push_lit_stk(b, 0, STK_INT);
    } else if (b->pop_typ1 == STK_FIELD_MISSING) {
        push_lit_stk(b, 1, STK_INT);
    } else {
        push_lit_stk(b, 0, STK_INT);
    }
}

/* [426], [427] */
static void x_num_names(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, 0, STK_INT);
        return;
    }
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit1);
    b->ex_buf_ptr = 0;
    b->num_names = 0;
    while (b->ex_buf_ptr < b->ex_buf_length) {
        name_scan_for_and(b, b->pop_lit1);
        b->num_names += 1;
    }
    push_lit_stk(b, b->num_names, STK_INT);
}

/* [429] */
static void x_preamble(Bib *b) {
    b->ex_buf_length = 0;
    b->preamble_ptr = 0;
    while (b->preamble_ptr < b->num_preamble_strings) {
        add_buf_pool(b, b->s_preamble[b->preamble_ptr]);
        b->preamble_ptr += 1;
    }
    add_pool_buf_and_push(b);
}

/* [430]-[433] */
static void x_purify(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit1);
    b->brace_level = 0;
    b->ex_buf_xptr = 0;
    b->ex_buf_ptr = 0;
    while (b->ex_buf_ptr < b->ex_buf_length) {
        int c = b->ex_buf[b->ex_buf_ptr];
        int cls = b->lex_class[c];
        if (cls == WHITE_SPACE || cls == SEP_CHAR) {
            b->ex_buf[b->ex_buf_xptr] = ' ';
            b->ex_buf_xptr += 1;
        } else if (cls == ALPHA || cls == NUMERIC) {
            b->ex_buf[b->ex_buf_xptr] = (uint8_t)c;
            b->ex_buf_xptr += 1;
        } else if (c == '{') {
            b->brace_level += 1;
            if (b->brace_level == 1 && b->ex_buf_ptr + 1 < b->ex_buf_length && b->ex_buf[b->ex_buf_ptr + 1] == '\\') {
                /* [432] */
                b->ex_buf_ptr += 1;
                while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0) {
                    b->ex_buf_ptr += 1;
                    b->ex_buf_yptr = b->ex_buf_ptr;
                    while (b->ex_buf_ptr < b->ex_buf_length && b->lex_class[b->ex_buf[b->ex_buf_ptr]] == ALPHA) {
                        b->ex_buf_ptr += 1;
                    }
                    b->control_seq_loc = bib_str_lookup(b, b->ex_buf, b->ex_buf_yptr, b->ex_buf_ptr - b->ex_buf_yptr, CONTROL_SEQ_ILK, false);
                    if (b->hash_found) {
                        /* [433] */
                        b->ex_buf[b->ex_buf_xptr] = b->ex_buf[b->ex_buf_yptr];
                        b->ex_buf_xptr += 1;
                        int code = b->ilk_info[b->control_seq_loc];
                        if (code == N_OE || code == N_OE_UPPER || code == N_AE || code == N_AE_UPPER || code == N_SS) {
                            b->ex_buf[b->ex_buf_xptr] = b->ex_buf[b->ex_buf_yptr + 1];
                            b->ex_buf_xptr += 1;
                        }
                    }
                    while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0 && b->ex_buf[b->ex_buf_ptr] != '\\') {
                        int d = b->ex_buf[b->ex_buf_ptr];
                        int dcls = b->lex_class[d];
                        if (dcls == ALPHA || dcls == NUMERIC) {
                            b->ex_buf[b->ex_buf_xptr] = (uint8_t)d;
                            b->ex_buf_xptr += 1;
                        } else if (d == '}') {
                            b->brace_level -= 1;
                        } else if (d == '{') {
                            b->brace_level += 1;
                        }
                        b->ex_buf_ptr += 1;
                    }
                }
                b->ex_buf_ptr -= 1;
            }
        } else if (c == '}') {
            if (b->brace_level > 0) {
                b->brace_level -= 1;
            }
        }
        b->ex_buf_ptr += 1;
    }
    b->ex_buf_length = b->ex_buf_xptr;
    add_pool_buf_and_push(b);
}

/* [434] */
static void x_quote(Bib *b) {
    bib_str_room(b, 1);
    bib_append_char(b, '"');
    push_lit_stk(b, bib_make_string(b), STK_STR);
}

/* [437], [438] */
static void x_substring(Bib *b) {
    pop3(b);
    if (b->pop_typ1 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ2 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ3 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit3, b->pop_typ3, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->sp_length = bib_length(b, b->pop_lit3);
    if (b->pop_lit1 >= b->sp_length && (b->pop_lit2 == 1 || b->pop_lit2 == -1)) {
        repush_string(b);
        return;
    }
    if (b->pop_lit1 <= 0 || b->pop_lit2 == 0 || b->pop_lit2 > b->sp_length || b->pop_lit2 < -b->sp_length) {
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_lit2 > 0) {
        if (b->pop_lit1 > b->sp_length - (b->pop_lit2 - 1)) {
            b->pop_lit1 = b->sp_length - (b->pop_lit2 - 1);
        }
        b->sp_ptr = b->str_start[b->pop_lit3] + (b->pop_lit2 - 1);
        b->sp_end = b->sp_ptr + b->pop_lit1;
        if (b->pop_lit2 == 1 && b->pop_lit3 >= b->cmd_str_ptr) {
            b->str_start[b->pop_lit3 + 1] = b->sp_end;
            bib_unflush_string(b);
            b->lit_stk_ptr += 1;
            return;
        }
    } else {
        b->pop_lit2 = -b->pop_lit2;
        if (b->pop_lit1 > b->sp_length - (b->pop_lit2 - 1)) {
            b->pop_lit1 = b->sp_length - (b->pop_lit2 - 1);
        }
        b->sp_end = b->str_start[b->pop_lit3 + 1] - (b->pop_lit2 - 1);
        b->sp_ptr = b->sp_end - b->pop_lit1;
    }
    bib_str_room(b, b->sp_end - b->sp_ptr);
    while (b->sp_ptr < b->sp_end) {
        bib_append_char(b, b->str_pool[b->sp_ptr]);
        b->sp_ptr += 1;
    }
    push_lit_stk(b, bib_make_string(b), STK_STR);
}

/* [439], [440] */
static void x_swap(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_STR || b->pop_lit1 < b->cmd_str_ptr) {
        push_lit_stk(b, b->pop_lit1, b->pop_typ1);
        if (b->pop_typ2 == STK_STR && b->pop_lit2 >= b->cmd_str_ptr) {
            bib_unflush_string(b);
        }
        push_lit_stk(b, b->pop_lit2, b->pop_typ2);
    } else if (b->pop_typ2 != STK_STR || b->pop_lit2 < b->cmd_str_ptr) {
        bib_unflush_string(b);
        push_lit_stk(b, b->pop_lit1, STK_STR);
        push_lit_stk(b, b->pop_lit2, b->pop_typ2);
    } else {
        b->ex_buf_length = 0;
        add_buf_pool(b, b->pop_lit2);
        append_pool_str(b, b->pop_lit1);
        push_lit_stk(b, bib_make_string(b), STK_STR);
        add_pool_buf_and_push(b);
    }
}

/* [441], [442] */
static void x_text_length(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->num_text_chars = 0;
    b->sp_ptr = b->str_start[b->pop_lit1];
    b->sp_end = b->str_start[b->pop_lit1 + 1];
    b->sp_brace_level = 0;
    while (b->sp_ptr < b->sp_end) {
        b->sp_ptr += 1;
        int c = b->str_pool[b->sp_ptr - 1];
        if (c == '{') {
            b->sp_brace_level += 1;
            if (b->sp_brace_level == 1 && b->sp_ptr < b->sp_end && b->str_pool[b->sp_ptr] == '\\') {
                b->sp_ptr += 1;
                while (b->sp_ptr < b->sp_end && b->sp_brace_level > 0) {
                    if (b->str_pool[b->sp_ptr] == '}') {
                        b->sp_brace_level -= 1;
                    } else if (b->str_pool[b->sp_ptr] == '{') {
                        b->sp_brace_level += 1;
                    }
                    b->sp_ptr += 1;
                }
                b->num_text_chars += 1;
            }
        } else if (c == '}') {
            if (b->sp_brace_level > 0) {
                b->sp_brace_level -= 1;
            }
        } else {
            b->num_text_chars += 1;
        }
    }
    push_lit_stk(b, b->num_text_chars, STK_INT);
}

/* [443]-[445] */
static void x_text_prefix(Bib *b) {
    pop2(b);
    if (b->pop_typ1 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_typ2 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_STR);
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    if (b->pop_lit1 <= 0) {
        push_lit_stk(b, b->s_null, STK_STR);
        return;
    }
    b->sp_ptr = b->str_start[b->pop_lit2];
    b->sp_end = b->str_start[b->pop_lit2 + 1];
    /* [445] */
    b->num_text_chars = 0;
    b->sp_brace_level = 0;
    b->sp_xptr1 = b->sp_ptr;
    while (b->sp_xptr1 < b->sp_end && b->num_text_chars < b->pop_lit1) {
        b->sp_xptr1 += 1;
        int c = b->str_pool[b->sp_xptr1 - 1];
        if (c == '{') {
            b->sp_brace_level += 1;
            if (b->sp_brace_level == 1 && b->sp_xptr1 < b->sp_end && b->str_pool[b->sp_xptr1] == '\\') {
                b->sp_xptr1 += 1;
                while (b->sp_xptr1 < b->sp_end && b->sp_brace_level > 0) {
                    if (b->str_pool[b->sp_xptr1] == '}') {
                        b->sp_brace_level -= 1;
                    } else if (b->str_pool[b->sp_xptr1] == '{') {
                        b->sp_brace_level += 1;
                    }
                    b->sp_xptr1 += 1;
                }
                b->num_text_chars += 1;
            }
        } else if (c == '}') {
            if (b->sp_brace_level > 0) {
                b->sp_brace_level -= 1;
            }
        } else {
            b->num_text_chars += 1;
        }
    }
    b->sp_end = b->sp_xptr1;
    /* [444] with bibtex.ch's str_room */
    bib_str_room(b, b->sp_brace_level + b->sp_end - b->sp_ptr);
    if (b->pop_lit2 >= b->cmd_str_ptr) {
        b->pool_ptr = b->sp_end;
    } else {
        while (b->sp_ptr < b->sp_end) {
            bib_append_char(b, b->str_pool[b->sp_ptr]);
            b->sp_ptr += 1;
        }
    }
    while (b->sp_brace_level > 0) {
        bib_append_char(b, '}');
        b->sp_brace_level -= 1;
    }
    push_lit_stk(b, bib_make_string(b), STK_STR);
}

/* [447] */
static void x_type(Bib *b) {
    if (!b->mess_with_entries) {
        bst_cant_mess_with_entries_print(b);
        return;
    }
    int type = b->type_list[b->cite_ptr];
    if (type == b->undefined || type == BIB_EMPTY) {
        push_lit_stk(b, b->s_null, STK_STR);
    } else {
        push_lit_stk(b, b->hash_text[type], STK_STR);
    }
}

/* [448] */
static void x_warning(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        return;
    }
    bib_print(b, "Warning--");
    print_lit(b, b->pop_lit1, b->pop_typ1);
    bib_mark_warning(b);
}

/* [450]-[453] */
static void x_width(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
        push_lit_stk(b, 0, STK_INT);
        return;
    }
    b->ex_buf_length = 0;
    add_buf_pool(b, b->pop_lit1);
    b->string_width = 0;
    b->brace_level = 0;
    b->ex_buf_ptr = 0;
    while (b->ex_buf_ptr < b->ex_buf_length) {
        int c = b->ex_buf[b->ex_buf_ptr];
        if (c == '{') {
            b->brace_level += 1;
            if (b->brace_level == 1 && b->ex_buf_ptr + 1 < b->ex_buf_length && b->ex_buf[b->ex_buf_ptr + 1] == '\\') {
                /* [452] */
                b->ex_buf_ptr += 1;
                while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0) {
                    b->ex_buf_ptr += 1;
                    b->ex_buf_xptr = b->ex_buf_ptr;
                    while (b->ex_buf_ptr < b->ex_buf_length && b->lex_class[b->ex_buf[b->ex_buf_ptr]] == ALPHA) {
                        b->ex_buf_ptr += 1;
                    }
                    if (b->ex_buf_ptr < b->ex_buf_length && b->ex_buf_ptr == b->ex_buf_xptr) {
                        b->ex_buf_ptr += 1;
                    } else {
                        b->control_seq_loc = bib_str_lookup(b, b->ex_buf, b->ex_buf_xptr, b->ex_buf_ptr - b->ex_buf_xptr, CONTROL_SEQ_ILK, false);
                        if (b->hash_found) {
                            /* [453] */
                            switch (b->ilk_info[b->control_seq_loc]) {
                            case N_SS:
                                b->string_width = wrap_add(b->string_width, SS_WIDTH);
                                break;
                            case N_AE:
                                b->string_width = wrap_add(b->string_width, AE_WIDTH);
                                break;
                            case N_OE:
                                b->string_width = wrap_add(b->string_width, OE_WIDTH);
                                break;
                            case N_AE_UPPER:
                                b->string_width = wrap_add(b->string_width, UPPER_AE_WIDTH);
                                break;
                            case N_OE_UPPER:
                                b->string_width = wrap_add(b->string_width, UPPER_OE_WIDTH);
                                break;
                            default:
                                b->string_width = wrap_add(b->string_width, b->char_width[b->ex_buf[b->ex_buf_xptr]]);
                                break;
                            }
                        }
                    }
                    while (b->ex_buf_ptr < b->ex_buf_length && b->lex_class[b->ex_buf[b->ex_buf_ptr]] == WHITE_SPACE) {
                        b->ex_buf_ptr += 1;
                    }
                    while (b->ex_buf_ptr < b->ex_buf_length && b->brace_level > 0 && b->ex_buf[b->ex_buf_ptr] != '\\') {
                        int d = b->ex_buf[b->ex_buf_ptr];
                        if (d == '}') {
                            b->brace_level -= 1;
                        } else if (d == '{') {
                            b->brace_level += 1;
                        } else {
                            b->string_width = wrap_add(b->string_width, b->char_width[d]);
                        }
                        b->ex_buf_ptr += 1;
                    }
                }
                b->ex_buf_ptr -= 1;
            } else {
                b->string_width = wrap_add(b->string_width, b->char_width['{']);
            }
        } else if (c == '}') {
            decr_brace_level(b, b->pop_lit1);
            b->string_width = wrap_add(b->string_width, b->char_width['}']);
        } else {
            b->string_width = wrap_add(b->string_width, b->char_width[c]);
        }
        b->ex_buf_ptr += 1;
    }
    check_brace_level(b, b->pop_lit1);
    push_lit_stk(b, b->string_width, STK_INT);
}

/* [454] */
static void x_write(Bib *b) {
    pop1(b);
    if (b->pop_typ1 != STK_STR) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_STR);
    } else {
        add_out_pool(b, b->pop_lit1);
    }
}

/* [421] */
static void x_if(Bib *b) {
    pop3(b);
    if (b->pop_typ1 != STK_FN) {
        print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_FN);
    } else if (b->pop_typ2 != STK_FN) {
        print_wrong_stk_lit(b, b->pop_lit2, b->pop_typ2, STK_FN);
    } else if (b->pop_typ3 != STK_INT) {
        print_wrong_stk_lit(b, b->pop_lit3, b->pop_typ3, STK_INT);
    } else if (b->pop_lit3 > 0) {
        bib_execute_fn(b, b->pop_lit2);
    } else {
        bib_execute_fn(b, b->pop_lit1);
    }
}

/* [449]: the two functions are locals of execute_fn in bibtex.web, kept per call */
static void x_while(Bib *b) {
    int r_pop_lt1 = 0;
    int r_pop_lt2 = 0;
    int r_pop_tp1 = 0;
    int r_pop_tp2 = 0;
    pop_lit_stk(b, &r_pop_lt1, &r_pop_tp1);
    pop_lit_stk(b, &r_pop_lt2, &r_pop_tp2);
    if (r_pop_tp1 != STK_FN) {
        print_wrong_stk_lit(b, r_pop_lt1, r_pop_tp1, STK_FN);
        return;
    }
    if (r_pop_tp2 != STK_FN) {
        print_wrong_stk_lit(b, r_pop_lt2, r_pop_tp2, STK_FN);
        return;
    }
    for (;;) {
        bib_execute_fn(b, r_pop_lt2);
        pop1(b);
        if (b->pop_typ1 != STK_INT) {
            print_wrong_stk_lit(b, b->pop_lit1, b->pop_typ1, STK_INT);
            return;
        }
        if (b->pop_lit1 <= 0) {
            return;
        }
        bib_execute_fn(b, r_pop_lt1);
    }
}

/* [341], [363], [425], [428], [435], [436], [446] */
static void execute_built_in(Bib *b, int ex_fn_loc) {
    int which = b->ilk_info[ex_fn_loc];
    if (which < 0 || which >= NUM_BLT_IN_FNS) {
        bib_confusion(b, "Unknown built-in function");
    }
    b->execution_count[which] += 1;
    switch (which) {
    case N_EQUALS:
        x_equals(b);
        break;
    case N_GREATER_THAN:
        x_greater_than(b);
        break;
    case N_LESS_THAN:
        x_less_than(b);
        break;
    case N_PLUS:
        x_plus(b);
        break;
    case N_MINUS:
        x_minus(b);
        break;
    case N_CONCATENATE:
        x_concatenate(b);
        break;
    case N_GETS:
        x_gets(b);
        break;
    case N_ADD_PERIOD:
        x_add_period(b);
        break;
    case N_CALL_TYPE:
        if (!b->mess_with_entries) {
            bst_cant_mess_with_entries_print(b);
        } else if (b->type_list[b->cite_ptr] == b->undefined) {
            bib_execute_fn(b, b->b_default);
        } else if (b->type_list[b->cite_ptr] == BIB_EMPTY) {
            /* nothing to do */
        } else {
            bib_execute_fn(b, b->type_list[b->cite_ptr]);
        }
        break;
    case N_CHANGE_CASE:
        x_change_case(b);
        break;
    case N_CHR_TO_INT:
        x_chr_to_int(b);
        break;
    case N_CITE:
        x_cite(b);
        break;
    case N_DUPLICATE:
        x_duplicate(b);
        break;
    case N_EMPTY:
        x_empty(b);
        break;
    case N_FORMAT_NAME:
        x_format_name(b);
        break;
    case N_IF:
        x_if(b);
        break;
    case N_INT_TO_CHR:
        x_int_to_chr(b);
        break;
    case N_INT_TO_STR:
        x_int_to_str(b);
        break;
    case N_MISSING:
        x_missing(b);
        break;
    case N_NEWLINE:
        bib_output_bbl_line(b);
        break;
    case N_NUM_NAMES:
        x_num_names(b);
        break;
    case N_POP:
        pop1(b);
        break;
    case N_PREAMBLE:
        x_preamble(b);
        break;
    case N_PURIFY:
        x_purify(b);
        break;
    case N_QUOTE:
        x_quote(b);
        break;
    case N_SKIP:
        break;
    case N_STACK:
        pop_whole_stack(b);
        break;
    case N_SUBSTRING:
        x_substring(b);
        break;
    case N_SWAP:
        x_swap(b);
        break;
    case N_TEXT_LENGTH:
        x_text_length(b);
        break;
    case N_TEXT_PREFIX:
        x_text_prefix(b);
        break;
    case N_TOP_STACK:
        pop_top_and_print(b);
        break;
    case N_TYPE:
        x_type(b);
        break;
    case N_WARNING:
        x_warning(b);
        break;
    case N_WHILE:
        x_while(b);
        break;
    case N_WIDTH:
        x_width(b);
        break;
    case N_WRITE:
        x_write(b);
        break;
    default:
        bib_confusion(b, "Unknown built-in function");
    }
}

/* [325]-[330] */
void bib_execute_fn(Bib *b, int ex_fn_loc) {
    switch (b->fn_type[ex_fn_loc]) {
    case BUILT_IN:
        execute_built_in(b, ex_fn_loc);
        break;
    case WIZ_DEFINED: {
        int wiz_ptr = b->ilk_info[ex_fn_loc];
        while (b->wiz_functions[wiz_ptr] != b->end_of_def) {
            if (b->wiz_functions[wiz_ptr] != QUOTE_NEXT_FN) {
                bib_execute_fn(b, b->wiz_functions[wiz_ptr]);
            } else {
                wiz_ptr += 1;
                push_lit_stk(b, b->wiz_functions[wiz_ptr], STK_FN);
            }
            wiz_ptr += 1;
        }
        break;
    }
    case INT_LITERAL:
        push_lit_stk(b, b->ilk_info[ex_fn_loc], STK_INT);
        break;
    case STR_LITERAL:
        push_lit_stk(b, b->hash_text[ex_fn_loc], STK_STR);
        break;
    case FIELD:
        if (!b->mess_with_entries) {
            bst_cant_mess_with_entries_print(b);
            break;
        }
        b->field_ptr = b->cite_ptr * b->num_fields + b->ilk_info[ex_fn_loc];
        if (b->field_ptr >= b->max_fields) {
            bib_confusion(b, "field_info index is out of range");
        }
        if (b->field_info[b->field_ptr] == BIB_MISSING) {
            push_lit_stk(b, b->hash_text[ex_fn_loc], STK_FIELD_MISSING);
        } else {
            push_lit_stk(b, b->field_info[b->field_ptr], STK_STR);
        }
        break;
    case INT_ENTRY_VAR:
        if (!b->mess_with_entries) {
            bst_cant_mess_with_entries_print(b);
        } else {
            push_lit_stk(b, b->entry_ints[b->cite_ptr * b->num_ent_ints + b->ilk_info[ex_fn_loc]], STK_INT);
        }
        break;
    case STR_ENTRY_VAR: {
        if (!b->mess_with_entries) {
            bst_cant_mess_with_entries_print(b);
            break;
        }
        b->str_ent_ptr = b->cite_ptr * b->num_ent_strs + b->ilk_info[ex_fn_loc];
        uint8_t *source = entry_str(b, b->str_ent_ptr);
        b->ex_buf_ptr = 0;
        while (source[b->ex_buf_ptr] != END_OF_STRING) {
            append_ex_buf_char(b, source[b->ex_buf_ptr]);
        }
        b->ex_buf_length = b->ex_buf_ptr;
        add_pool_buf_and_push(b);
        break;
    }
    case INT_GLOBAL_VAR:
        push_lit_stk(b, b->ilk_info[ex_fn_loc], STK_INT);
        break;
    case STR_GLOBAL_VAR:
        b->str_glb_ptr = b->ilk_info[ex_fn_loc];
        if (b->glb_str_ptr[b->str_glb_ptr] > 0) {
            push_lit_stk(b, b->glb_str_ptr[b->str_glb_ptr], STK_STR);
        } else {
            int n = b->glb_str_end[b->str_glb_ptr];
            bib_str_room(b, n);
            const uint8_t *source = b->global_strs[b->str_glb_ptr].data;
            for (b->glob_chr_ptr = 0; b->glob_chr_ptr < n; ++b->glob_chr_ptr) {
                bib_append_char(b, source[b->glob_chr_ptr]);
            }
            push_lit_stk(b, bib_make_string(b), STK_STR);
        }
        break;
    default:
        bib_confusion(b, "Unknown function class");
    }
}
