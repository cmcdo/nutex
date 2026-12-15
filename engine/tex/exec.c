/* Main control: assignments, grouping, \show, messages and the vertical-mode command loop. */
#include "tex.h"
#include "font.h"

#include <stdlib.h>
#include <string.h>

enum { PREFIX_LONG = 1, PREFIX_OUTER = 2, PREFIX_GLOBAL = 4, PREFIX_PROTECTED = 8 };

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }

/* ---- printing cell contents (TeX's show_eqtb) and tracing of assignments ---- */

static void print_cell_value(TexState *s, Cell cell) {
    Value v = cell_get(s, cell);
    uint32_t index = CELL_INDEX(cell);
    switch (CELL_REGION(cell)) {
    case REGION_MEANING: {
        print_cs_plain(s, (NameId)index);
        print_char(s, '=');
        int cmd = MEANING_CMD(v);
        print_cmd_chr(s, cmd, (long)MEANING_OPERAND(v));
        if (cmd >= CMD_CALL) {
            print_char(s, ':');
            const TokList *l = toktab_get(s, (uint32_t)MEANING_OPERAND(v));
            show_token_list(s, l->tokens, l->length, 32);
        }
        break;
    }
    case REGION_INT: print_cmd_chr(s, CMD_ASSIGN_INT, cell); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_COUNT: print_cmd_chr(s, CMD_ASSIGN_INT, cell); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_DIMEN: case REGION_DIMENREG:
        print_cmd_chr(s, CMD_ASSIGN_DIMEN, cell); print_char(s, '='); print_scaled(s, (long)v); print_str(s, "pt");
        break;
    case REGION_GLUE: case REGION_SKIP:
        print_cmd_chr(s, CMD_ASSIGN_GLUE, cell); print_char(s, '='); print_spec(s, glue_get(s, (long)v), "pt");
        break;
    case REGION_MUGLUE: case REGION_MUSKIP:
        print_cmd_chr(s, CMD_ASSIGN_MU_GLUE, cell); print_char(s, '='); print_spec(s, glue_get(s, (long)v), "mu");
        break;
    case REGION_TOKS: case REGION_TOKSREG: {
        print_cmd_chr(s, CMD_ASSIGN_TOKS, cell);
        print_char(s, '=');
        const TokList *l = toktab_get(s, (uint32_t)v);
        if (l->length) show_token_list(s, l->tokens, l->length, 32);
        break;
    }
    case REGION_CATCODE: print_esc_lit(s, "catcode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_LCCODE: print_esc_lit(s, "lccode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_UCCODE: print_esc_lit(s, "uccode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_SFCODE: print_esc_lit(s, "sfcode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_MATHCODE: print_esc_lit(s, "mathcode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_DELCODE: print_esc_lit(s, "delcode"); print_int(s, index); print_char(s, '='); print_int(s, (long)v); break;
    case REGION_FONTSEL:
        if (index == FONTSEL_CURRENT) print_str(s, "current font");
        else if (index < 16) { print_esc_lit(s, "textfont"); print_int(s, index); }
        else if (index < 32) { print_esc_lit(s, "scriptfont"); print_int(s, index - 16); }
        else if (index < 48) { print_esc_lit(s, "scriptscriptfont"); print_int(s, index - 32); }
        else if (index < FONTSEL_WIDE + 256) { print_esc_lit(s, "textfont"); print_int(s, index - FONTSEL_WIDE); }
        else if (index < FONTSEL_WIDE + 512) { print_esc_lit(s, "scriptfont"); print_int(s, index - FONTSEL_WIDE - 256); }
        else { print_esc_lit(s, "scriptscriptfont"); print_int(s, index - FONTSEL_WIDE - 512); }
        print_char(s, '=');
        print_font_id(s, v);
        break;
    case REGION_BOX:
        print_esc_lit(s, "box"); print_int(s, index); print_char(s, '=');
        if (v == 0) print_str(s, "void"); else show_box_brief(s, s->toktab.boxes[(uint32_t)v]);
        break;
    case REGION_PSEUDO:
        if (index == PS_PARSHAPE) {
            print_esc_lit(s, "parshape");
            print_char(s, '=');
            const TokList *l = toktab_get(s, (uint32_t)v);
            print_int(s, l->length ? (long)l->tokens[0] : 0);
        } else {
            static const char *names[] = {"interlinepenalties", "clubpenalties", "widowpenalties", "displaywidowpenalties"};
            if (index >= PS_INTERLINEPENALTIES && index <= PS_DISPLAYWIDOWPENALTIES) {
                print_esc_lit(s, names[index - PS_INTERLINEPENALTIES]);
                print_char(s, '=');
                const TokList *l = toktab_get(s, (uint32_t)v);
                print_int(s, l->length ? (long)l->tokens[0] : 0);
            }
        }
        break;
    default: break;
    }
}

static void trace_cell(TexState *s, const char *what, Cell cell) {
    bool old = begin_diagnostic(s);
    print_char(s, '{');
    print_str(s, what);
    print_char(s, ' ');
    print_cell_value(s, cell);
    print_char(s, '}');
    end_diagnostic(s, false, old);
}

/* eq_define and friends: every assignment a user can make goes through here. `fresh` marks a
 * value that TeX would have built as a new token list: it is never "reassigning", even when
 * our hash-consed list happens to be identical to the old one. */
void cell_assign_ex(TexState *s, Cell cell, Value value, bool global, bool fresh) {
    bool tracing = s->etex_mode && int_par(s, INT_TRACINGASSIGNS) > 0;
    if (s->etex_mode && !global && !fresh && !tracing) {
        AssignTest test = rec_assign_test(s, cell, value);
        switch (test) {
        case ASSIGN_TEST_READ:
            break;
        case ASSIGN_TEST_SET:
            cell_set(s, cell, value, false);
            return;
        case ASSIGN_TEST_SAME:
            return;
        }
    }
    if (s->etex_mode && !global && !fresh && cell_get(s, cell) == value) {
        if (tracing) trace_cell(s, "reassigning", cell);
        return;
    }
    if (tracing) trace_cell(s, global ? "globally changing" : "changing", cell);
    cell_set(s, cell, value, global);
    if (s->etex_mode && int_par(s, INT_TRACINGASSIGNS) > 0) trace_cell(s, "into", cell);
}

void cell_assign(TexState *s, Cell cell, Value value, bool global) { cell_assign_ex(s, cell, value, global, false); }

/* ---- grouping ---- */

void print_group(TexState *s, int group, int level, long line, bool entered) {
    switch (group) {
    case BOTTOM_LEVEL: print_str(s, "bottom level"); return;
    case SIMPLE_GROUP: case SEMI_SIMPLE_GROUP:
        if (group == SEMI_SIMPLE_GROUP) print_str(s, "semi ");
        print_str(s, "simple");
        break;
    case HBOX_GROUP: case ADJUSTED_HBOX_GROUP:
        if (group == ADJUSTED_HBOX_GROUP) print_str(s, "adjusted ");
        print_str(s, "hbox");
        break;
    case VBOX_GROUP: print_str(s, "vbox"); break;
    case VTOP_GROUP: print_str(s, "vtop"); break;
    case ALIGN_GROUP: case NO_ALIGN_GROUP:
        if (group == NO_ALIGN_GROUP) print_str(s, "no ");
        print_str(s, "align");
        break;
    case OUTPUT_GROUP: print_str(s, "output"); break;
    case DISC_GROUP: print_str(s, "disc"); break;
    case INSERT_GROUP: print_str(s, "insert"); break;
    case VCENTER_GROUP: print_str(s, "vcenter"); break;
    default:
        print_str(s, "math");
        if (group == MATH_CHOICE_GROUP) print_str(s, " choice");
        else if (group == MATH_SHIFT_GROUP) print_str(s, " shift");
        else if (group == MATH_LEFT_GROUP) print_str(s, " left");
        break;
    }
    print_str(s, " group (level ");
    print_int(s, level);
    print_char(s, ')');
    if (line != 0) {
        print_str(s, entered ? " entered at line " : " at line ");
        print_int(s, line);
    }
}

void new_save_level(TexState *s, int group) {
    s->save = xgrow(s->save, &s->save_capacity, s->save_length + 1, sizeof *s->save, 64);
    if (s->group_depth == 254) {
        print_err(s, "TeX capacity exceeded, sorry [grouping levels=255]");
        error_end_fatal(s);
    }
    SaveEntry *e = &s->save[s->save_length++];
    memset(e, 0, sizeof *e);
    e->kind = SAVE_BOUNDARY;
    e->group = (uint8_t)s->cur_group;
    e->value = current_line_raw(s);        /* only a later print of it counts as looking at the line */
    e->cell = 0;
    e->level = SAVE_LINE_OTHER;
    if (s->input_file != 0 && s->input[s->input_file - 1].serial == s->unit_anchor_serial) {
        e->level = SAVE_LINE_UNIT;
    }
    s->cur_group = group;
    ++s->group_depth;
    if (s->etex_mode && int_par(s, INT_TRACINGGROUPS) > 0) {
        bool old = begin_diagnostic(s);
        print_char(s, '{');
        print_str(s, "entering ");
        print_group(s, s->cur_group, s->group_depth, current_line(s), false);
        print_char(s, '}');
        end_diagnostic(s, false, old);
    }
}

void save_push_restore(TexState *s, Cell cell, Value old_value, uint32_t old_level) {
    s->save = xgrow(s->save, &s->save_capacity, s->save_length + 1, sizeof *s->save, 64);
    if (s->save_length >= 100000) {
        print_err(s, "TeX capacity exceeded, sorry [save size=100000]");
        error_end_fatal(s);
    }
    SaveEntry *e = &s->save[s->save_length++];
    memset(e, 0, sizeof *e);            /* entries are compared whole (record.c) */
    e->kind = SAVE_RESTORE;
    e->cell = cell;
    e->value = old_value;
    e->level = old_level;
}

static void save_for_after(TexState *s, Token t) {
    if (s->group_depth > 0) {
        s->save = xgrow(s->save, &s->save_capacity, s->save_length + 1, sizeof *s->save, 64);
        SaveEntry *e = &s->save[s->save_length++];
        memset(e, 0, sizeof *e);
        e->kind = SAVE_TOKEN;
        e->value = t;
    }
}

void unsave(TexState *s) {
    if (s->group_depth == 0) tex_fatal(s, "This can't happen (curlevel)");
    Token saved_tok = s->cur_tok;
    for (;;) {
        rec_note_pop(s, s->save_length - 1);
        SaveEntry e = s->save[--s->save_length];
        if (e.kind == SAVE_BOUNDARY) {
            rec_note_pop_entry(s, s->save_length, 0, POP_BOUNDARY);
            if (s->etex_mode && int_par(s, INT_TRACINGGROUPS) > 0) {
                s->unit_reads_save_line = true;
                s->unit_uses_line = true;           /* the entry may have been made by this very unit */
                bool old = begin_diagnostic(s);
                print_char(s, '{');
                print_str(s, "leaving ");
                print_group(s, s->cur_group, s->group_depth, e.value, true);
                print_char(s, '}');
                end_diagnostic(s, false, old);
            }
            s->cur_group = e.group;
            --s->group_depth;
            break;
        }
        if (e.kind == SAVE_TOKEN) {
            s->cur_tok = (Token)e.value;
            back_input(s);
            continue;
        }
        Region *region = &s->regions[CELL_REGION(e.cell)];
        size_t index = CELL_INDEX(e.cell);
        if (region->level[index] == 0) {
            rec_note_level_read(s, e.cell);     /* retained or restored depends on the cell's level */
            rec_note_pop_entry(s, s->save_length, e.cell, POP_RETAINED);
            if (int_par(s, INT_TRACINGRESTORES) > 0) trace_cell(s, "retaining", e.cell);
            /* the saved value is dropped, and with it the save stack's hold on its list */
            if (region->holds_toks) toktab_release(s, cell_tok_index(e.cell, e.value));
        } else {
            cell_note_write(s, e.cell, true);
            /* the cell gives up its current list; the save stack's hold passes to the cell */
            uint32_t outgoing = region->holds_toks ? cell_tok_index(e.cell, region->data[index]) : 0;
            region->data[index] = e.value;
            region->level[index] = e.level;
            rec_note_pop_entry(s, s->save_length, e.cell, POP_RESTORED);     /* (before the trace, which reads the value restored) */
            if (int_par(s, INT_TRACINGRESTORES) > 0) trace_cell(s, "restoring", e.cell);
            if (outgoing) toktab_release(s, outgoing);
        }
    }
    s->cur_tok = saved_tok;
}

/* ---- the \show family ---- */

static void print_if_line(TexState *s, long l) {
    if (l != 0) {
        s->unit_uses_line = true; print_str(s, " entered on line "); print_int(s, l); }
}

void show_save_groups(TexState *s) {
    rec_note_save_read_all(s);
    s->unit_reads_save_line = true;
    s->unit_uses_line = true;           /* a boundary opened inside this very unit has its line in the body: moving the unit moves it (edit fuzzer) */
    long p = (long)s->nest_len - 1;
    size_t pos = s->save_length;
    int level = s->group_depth, group = s->cur_group;
    int a = 1;
    print_nl(s, "");
    print_ln(s);
    for (;;) {
        print_nl(s, "### ");
        long line = 0;
        if (group != BOTTOM_LEVEL) {
            while (pos > 0 && s->save[pos - 1].kind != SAVE_BOUNDARY) --pos;
            line = s->save[pos - 1].value;
        }
        if (line != 0) s->unit_uses_line = true;      /* the entry may have been made by this very unit */
        print_group(s, group, level, line, true);
        if (group == BOTTOM_LEVEL) break;
        int m;
        do {
            m = s->nest[p].mode;
            if (p > 0) --p; else m = VMODE_ID;
        } while (m == HMODE_ID);
        print_str(s, " (");
        const char *name = NULL;
        bool found1 = false, found2 = false, no_context = false;
        const NestFrame *own = (size_t)(p + 1) < s->nest_len ? &s->nest[p + 1] : NULL;
        switch (group) {
        case SIMPLE_GROUP: ++p; found2 = true; break;
        case HBOX_GROUP: case ADJUSTED_HBOX_GROUP: name = "hbox"; break;
        case VBOX_GROUP: name = "vbox"; break;
        case VTOP_GROUP: name = "vtop"; break;
        case DISC_GROUP:
            print_esc_lit(s, "discretionary");
            for (int i = 1; i <= 3; ++i) if (own && i <= own->saved_num) print_str(s, "{}");
            found2 = true;
            break;
        case INSERT_GROUP:
            /* pdfTeX (like e-TeX) prints \insert0 here whatever the number was, and never \vadjust:
             * the value it reads from the save stack is not the insertion number */
            print_esc_lit(s, "insert");
            print_int(s, 0);
            found2 = true;
            break;
        case SEMI_SIMPLE_GROUP: ++p; print_esc_lit(s, "begingroup"); break;
        /* math (M6) */
        case MATH_GROUP: found2 = true; break;
        case MATH_CHOICE_GROUP:
            print_esc_lit(s, "mathchoice");
            for (int i = 1; i <= 3; ++i) if (own && i <= own->saved_num) print_str(s, "{}");
            found2 = true;
            break;
        case VCENTER_GROUP: {
            print_esc_lit(s, "vcenter");
            if (own && own->spec_dimen != 0) {
                print_char(s, ' ');
                print_str(s, own->spec_code == EXACTLY ? "to" : "spread");
                print_scaled(s, own->spec_dimen);
                print_str(s, "pt");
            }
            found2 = true;
            break;
        }
        case MATH_SHIFT_GROUP:
            if (m == MMODE_ID) print_char(s, '$');
            else if (s->nest[p].mode == MMODE_ID) { print_cmd_chr(s, CMD_EQ_NO, own ? own->saved_num : 0); break; }
            print_char(s, '$');
            break;
        case MATH_LEFT_GROUP:
            print_esc_lit(s, own && own->delim_ptr && own->delim_ptr->type == N_LEFT ? "left" : "middle");
            break;
        /* alignments (M7); `a` is e-TeX's: 0 outside any alignment entry, 1 inside an entry, -1 inside a \noalign */
        case ALIGN_GROUP:
            if (a == 0) { name = m == -VMODE_ID ? "halign" : "valign"; a = 1; no_context = true; }
            else {
                if (a == 1) print_str(s, "align entry"); else print_esc_lit(s, "cr");
                if (p >= a) p -= a;
                a = 0;
            }
            break;
        case NO_ALIGN_GROUP: ++p; a = -1; print_esc_lit(s, "noalign"); found2 = true; break;
        default: tex_fatal(s, "This can't happen (show_save_groups)");
        }
        (void)found1;
        if (name) {
            /* Show the box context */
            long i = own && !no_context ? own->box_context : 0;
            if (i != 0) {
                if (i < BOX_FLAG) {
                    int j = abs(s->nest[p].mode) == VMODE_ID ? CMD_HMOVE : CMD_VMOVE;
                    print_cmd_chr(s, j, i > 0 ? 0 : 1);
                    print_scaled(s, labs(i));
                    print_str(s, "pt");
                } else if (i < SHIP_OUT_FLAG) {
                    if (i >= GLOBAL_BOX_FLAG) { print_esc_lit(s, "global"); i -= GLOBAL_BOX_FLAG - BOX_FLAG; }
                    print_esc_lit(s, "setbox");
                    print_int(s, i - BOX_FLAG);
                    print_char(s, '=');
                } else print_cmd_chr(s, CMD_LEADER_SHIP, i - (LEADER_FLAG - SUB_A_LEADERS));
            }
            print_esc_lit(s, name);
            /* Show the box packaging info */
            if (own && own->spec_dimen != 0) {
                print_char(s, ' ');
                print_str(s, own->spec_code == EXACTLY ? "to" : "spread");
                print_scaled(s, own->spec_dimen);
                print_str(s, "pt");
            }
            found1 = true;
        }
        if (name || found2) print_char(s, '{');
        print_char(s, ')');
        group = s->save[pos - 1].group;
        --pos;
        --level;
    }
}

void show_whatever(TexState *s) {
    bool complete = false, old = false;
    {
        long stream = int_par(s, INT_SHOWSTREAM);
        if (stream >= 0 && stream <= 15) tex_unsupported(s, "\\showstream (show output redirected to a write stream)");
    }
    switch (s->cur_chr) {
    case SHOW_LISTS_CODE:
        old = begin_diagnostic(s);
        show_activities(s);
        complete = true;
        break;
    case SHOW_BOX_CODE: {
        long n = scan_register_num(s);
        Node *b = box_fetch(s, n);
        old = begin_diagnostic(s);
        print_nl(s, "> \\box");
        print_int(s, n);
        print_char(s, '=');
        if (!b) print_str(s, "void");
        else show_box_node(s, b);
        complete = true;
        break;
    }
    case SHOW_CODE:
        get_token(s);
        print_nl(s, "> ");
        if (s->cur_cs != NAME_NONE) { print_cs_plain(s, s->cur_cs); print_char(s, '='); }
        print_meaning(s);
        break;
    case SHOW_GROUPS:
        old = begin_diagnostic(s);
        show_save_groups(s);
        complete = true;
        break;
    case SHOW_IFS: {
        rec_note_cond_read(s, true);           /* (record.c, 5.49) */
        old = begin_diagnostic(s);
        print_nl(s, "");
        print_ln(s);
        if (s->cond_length == 0) { print_nl(s, "### "); print_str(s, "no active conditionals"); }
        else {
            long n = (long)s->cond_length;
            int t = s->cur_if, m = s->if_limit;
            long l = s->if_line;
            for (size_t i = s->cond_length; i-- > 0;) {
                print_nl(s, "### level ");
                print_int(s, n);
                print_str(s, ": ");
                print_cmd_chr(s, CMD_IF_TEST, t);
                if (m == FI_CODE) print_esc_lit(s, "else");
                print_if_line(s, l);
                --n;
                t = s->cond[i].cur_if; l = s->cond[i].line; m = s->cond[i].limit;
            }
        }
        complete = true;
        break;
    }
    default: {           /* \showthe, \showtokens */
        TokList *l = the_toks(s);
        print_nl(s, "> ");
        token_show(s, l);
        toklist_release(l);
        break;
    }
    }
    if (complete) {
        end_diagnostic(s, true, old);
        print_err(s, "OK");
    }
    /* common_ending: in scroll and batch modes \show is not counted as an error */
    history_at_least(s, HISTORY_MESSAGE);
    if (INTERACTION(s) < ERROR_STOP_MODE) {
        print_char(s, '.');
        show_context(s);
        print_ln(s);
        print_ln(s);
    } else {
        print_char(s, '.');
        show_context(s);
        print_ln(s);
        print_nl(s, "? ");
        tex_fatal(s, "Emergency stop");
    }
}

/* ---- messages ---- */

void issue_message(TexState *s) {
    long c = s->cur_chr;
    TokList *l = scan_toks(s, false, true);
    StrBuf *text = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = text;
    token_show(s, l);
    s->capture = saved;
    toklist_release(l);
    if (c == 0) {
        print_gap(s, (long)s->max_print_line - 2 - (long)text->length, INTERACTION(s) != BATCH_MODE);
        print_text_codes(s, text->data, text->length);
    } else {
        print_err(s, "");
        print_text_codes(s, text->data, text->length);
        const TokList *help = toktab_get(s, (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_ERRHELP)));
        error_end_help(s, help->length ? help : NULL);
    }
    sb_free(s, text);
}

/* ---- definitions ---- */

void get_r_token(TexState *s) {
    for (;;) {
        s->name_fetch = true;
        do {
            get_token(s);
        } while (s->cur_tok == TOK_CHAR(CAT_SPACER, ' '));
        s->name_fetch = false;
        if (s->cur_cs != NAME_NONE && !(s->cur_cs > s->frozen_protection && s->cur_cs <= s->frozen_last)) return;
        print_err(s, "Missing control sequence inserted");
        if (s->cur_cs == NAME_NONE) back_input(s);
        s->cur_tok = TOK_CS(s->frozen_protection);
        ins_error_end(s);
    }
}

void define_meaning(TexState *s, NameId id, int cmd, long chr, bool global) {
    cell_assign(s, CELL(REGION_MEANING, id), MEANING_MAKE(cmd, chr), global);
}

void cs_define_tokens(TexState *s, NameId id, TokList *list, int flags, bool global) {
    uint32_t index = toktab_intern(s, list);
    cell_assign_ex(s, CELL(REGION_MEANING, id), MEANING_MAKE(CMD_CALL + (flags & 3), index), global, true);
    toktab_drop_unheld(s, index);
}

static void do_register_command(TexState *s, bool global) {
    int q = s->cur_cmd;
    long arith_op = s->cur_chr;       /* CMD_ARITH: 0 advance, 1 multiply, 2 divide */
    bool is_register = q == CMD_REGISTER;
    int p;
    Cell cell = 0;
    if (!is_register) {
        get_x_token(s);
        if (s->cur_cmd >= CMD_ASSIGN_INT && s->cur_cmd <= CMD_ASSIGN_MU_GLUE) {
            cell = (Cell)s->cur_chr;
            p = s->cur_cmd - CMD_ASSIGN_INT;
            goto found;
        }
        if (s->cur_cmd != CMD_REGISTER) {
            print_err(s, "You can't use `");
            print_cmd_chr(s, s->cur_cmd, s->cur_chr);
            print_str(s, "' after ");
            print_cmd_chr(s, CMD_ARITH, arith_op);
            error_end(s);
            return;
        }
    }
    {
        p = (int)s->cur_chr;
        long n = scan_register_num(s);
        static const CellRegion regions[4] = {REGION_COUNT, REGION_DIMENREG, REGION_SKIP, REGION_MUSKIP};
        cell = CELL(regions[p], n);
    }
found:;
    /* the value the register has is an operand of \advance, \multiply and \divide; a plain assignment does not look at it */
    Value w = 0;
    if (!is_register) {
        w = cell_get(s, cell);
    }
    if (is_register) scan_optional_equals(s);
    else scan_keyword(s, "by");
    s->arith_error = false;
    long result;
    if (is_register || arith_op == 0) {
        if (p < GLUE_VAL) {
            if (p == INT_VAL) scan_int(s); else scan_normal_dimen(s);
            result = s->cur_val;
            if (!is_register) result = (int32_t)((uint32_t)result + (uint32_t)w);
        } else {
            scan_glue(s, p);
            result = s->cur_val;
            if (!is_register) {
                GlueSpec a = glue_get(s, result), b = glue_get(s, (long)w);
                a.width = (int32_t)((uint32_t)a.width + (uint32_t)b.width);
                if (a.stretch == 0) a.stretch_order = 0;
                if (a.stretch_order == b.stretch_order) a.stretch = (int32_t)((uint32_t)a.stretch + (uint32_t)b.stretch);
                else if (a.stretch_order < b.stretch_order && b.stretch != 0) { a.stretch = b.stretch; a.stretch_order = b.stretch_order; }
                if (a.shrink == 0) a.shrink_order = 0;
                if (a.shrink_order == b.shrink_order) a.shrink = (int32_t)((uint32_t)a.shrink + (uint32_t)b.shrink);
                else if (a.shrink_order < b.shrink_order && b.shrink != 0) { a.shrink = b.shrink; a.shrink_order = b.shrink_order; }
                result = glue_new(s, a);
            }
        }
    } else {
        scan_int(s);
        long d = s->cur_val;
        if (p < GLUE_VAL) {
            if (arith_op == 1) {
                if (p == INT_VAL) result = mult_and_add(s, (long)w, d, 0, 017777777777L);
                else result = nx_plus_y(s, (long)w, d, 0);
            } else result = x_over_n(s, (long)w, d, &s->remainder);
        } else {
            GlueSpec a = glue_get(s, (long)w);
            if (arith_op == 1) {
                a.width = (int32_t)nx_plus_y(s, a.width, d, 0);
                a.stretch = (int32_t)nx_plus_y(s, a.stretch, d, 0);
                a.shrink = (int32_t)nx_plus_y(s, a.shrink, d, 0);
            } else {
                a.width = (int32_t)x_over_n(s, a.width, d, &s->remainder);
                a.stretch = (int32_t)x_over_n(s, a.stretch, d, &s->remainder);
                a.shrink = (int32_t)x_over_n(s, a.shrink, d, &s->remainder);
            }
            result = glue_new(s, a);
        }
    }
    if (s->arith_error) {
        print_err(s, "Arithmetic overflow");
        error_end(s);
        return;
    }
    bool fresh = p >= GLUE_VAL && result != 0 && (!(is_register) || s->glue_fresh);
    cell_assign_ex(s, cell, result, global, fresh);
}

static void alter_aux(TexState *s) {
    long c = s->cur_chr;
    if (c != abs(s->mode)) {
        report_illegal_case(s);
        return;
    }
    scan_optional_equals(s);
    if (c == 1) {
        scan_normal_dimen(s);
        set_prev_depth(s, s->cur_val);
    } else {
        scan_int(s);
        if (s->cur_val <= 0 || s->cur_val > 32767) {
            print_err(s, "Bad space factor");
            print_str(s, " (");
            print_int(s, s->cur_val);
            print_char(s, ')');
            error_end(s);
        } else CURF(s)->space_factor = s->cur_val;
    }
}

static void new_interaction(TexState *s, int mode) {
    print_ln(s);
    cell_set(s, CELL(REGION_PSEUDO, PS_INTERACTION), mode, true);
}

static void alter_integer(TexState *s) {
    long c = s->cur_chr;
    scan_optional_equals(s);
    scan_int(s);
    if (c == 0) cell_set(s, CELL(REGION_PSEUDO, PS_DEADCYCLES), s->cur_val, true);
    else if (c == 2) {
        if (s->cur_val < BATCH_MODE || s->cur_val > ERROR_STOP_MODE) {
            print_err(s, "Bad interaction mode");
            print_str(s, " (");
            print_int(s, s->cur_val);
            print_char(s, ')');
            error_end(s);
        } else new_interaction(s, (int)s->cur_val);
    } else cell_set(s, CELL(REGION_PSEUDO, PS_INSERTPENALTIES), s->cur_val, true);
}

static void set_shape(TexState *s, bool global) {
    long q = s->cur_chr;
    scan_optional_equals(s);
    scan_int(s);
    long n = s->cur_val;
    /* TeX allocates the whole shape (2n+1 words, or n+1) before it reads a number */
    if (n > 0 && (q == 0 ? 2 * n + 1 : n + 1) >= 4998000L) {
        runaway(s);
        overflow(s, "main memory size", 5000000);
    }
    Cell cell = CELL(REGION_PSEUDO, q == 0 ? PS_PARSHAPE : PS_INTERLINEPENALTIES + (q - 1));
    TokBuf *buf = tb_new(s);
    if (n > 0) {
        tokbuf_push(buf, (Token)n);
        if (q > 0) for (long j = 0; j < n; ++j) { scan_int(s); tokbuf_push(buf, (Token)(int32_t)s->cur_val); }
        else for (long j = 0; j < n; ++j) {
            scan_normal_dimen(s); tokbuf_push(buf, (Token)(int32_t)s->cur_val);
            scan_normal_dimen(s); tokbuf_push(buf, (Token)(int32_t)s->cur_val);
        }
    }
    TokList *values = toklist_from_buf(buf);
    values->kind = TOKLIST_VALUES;
    uint32_t index = toktab_intern(s, values);
    tb_free(s, buf);
    cell_assign_ex(s, cell, index, global, index != 0);
    toktab_drop_unheld(s, index);
}

void prefixed_command(TexState *s) {
    int a = 0;
    while (s->cur_cmd == CMD_PREFIX) {
        if (!((a / s->cur_chr) & 1)) a += (int)s->cur_chr;
        do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
        if (!is_assignment_cmd(s->cur_cmd)) {
            print_err(s, "You can't use a prefix with `");
            print_cmd_chr(s, s->cur_cmd, s->cur_chr);
            print_char(s, '\'');
            back_error_end(s);
            return;
        }
        if (int_par(s, INT_TRACINGCOMMANDS) > 2 && s->etex_mode) show_cur_cmd_chr(s);
    }
    int j = 0;
    if (a >= 8) { j = 1; a -= 8; }
    if (s->cur_cmd != CMD_DEF && ((a % 4) != 0 || j != 0)) {
        print_err(s, "You can't use `");
        print_esc_lit(s, "long");
        print_str(s, "' or `");
        print_esc_lit(s, "outer");
        if (s->etex_mode) { print_str(s, "' or `"); print_esc_lit(s, "protected"); }
        print_str(s, "' with `");
        print_cmd_chr(s, s->cur_cmd, s->cur_chr);
        print_char(s, '\'');
        error_end(s);
    }
    long gd = int_par(s, INT_GLOBALDEFS);
    if (gd != 0) {
        if (gd < 0) { if (a >= 4) a -= 4; }
        else if (a < 4) a += 4;
    }
    bool global = a >= 4;

    switch (s->cur_cmd) {
    case CMD_SET_FONT:
        cell_assign(s, CELL(REGION_FONTSEL, FONTSEL_CURRENT), s->cur_chr, global);
        break;
    case CMD_DEF_FONT:
        if (s->cur_chr == 0) new_font(s, global);
        else copy_font_command(s, global, s->cur_chr == 2);
        break;
    case CMD_DEF: {
        if ((s->cur_chr & 1) && !global && gd >= 0) { a += 4; global = true; }
        bool e = s->cur_chr >= 2;
        get_r_token(s);
        NameId p = s->cur_cs;
        TokList *q = scan_toks(s, true, e);
        if (j) {
            TokBuf *b = tb_new(s);
            tokbuf_push(b, TOK_SPECIAL(SPEC_PROTECTED, 0));
            for (uint32_t i = 0; i < q->length; ++i) tokbuf_push(b, q->tokens[i]);
            toklist_release(q);
            q = toklist_from_buf(b);
            tb_free(s, b);
        }
        cs_define_tokens(s, p, q, a % 4, global);
        break;
    }
    case CMD_LET: {
        long n = s->cur_chr;
        get_r_token(s);
        NameId p = s->cur_cs;
        if (n == 0) {
            do get_token(s); while (s->cur_cmd == CAT_SPACER);
            if (s->cur_tok == TOK_CHAR(CAT_OTHER, '=')) {
                get_token(s);
                if (s->cur_cmd == CAT_SPACER) get_token(s);
            }
        } else {
            get_token(s);
            Token q = s->cur_tok;
            get_token(s);
            back_input(s);
            s->cur_tok = q;
            back_input(s);
        }
        define_meaning(s, p, s->cur_cmd, s->cur_chr, global);
        break;
    }
    case CMD_SHORTHAND_DEF: {
        long n = s->cur_chr;
        get_r_token(s);
        NameId p = s->cur_cs;
        define_meaning(s, p, CMD_RELAX, 256, global);
        scan_optional_equals(s);
        switch (n) {
        /* use the checked results: after an error they are 0, while cur_val keeps the bad number */
        case 0: define_meaning(s, p, CMD_CHAR_GIVEN, scan_char_num(s), global); break;
        case 1: define_meaning(s, p, CMD_MATH_GIVEN, scan_fifteen_bit_int(s), global); break;
        case 7: case 8: {
            long code = xetex_math_char(s, n == 8);
            define_meaning(s, p, CMD_XETEX_MATH_GIVEN, code, global);
            break;
        }
        default: {
            long r = scan_register_num(s);
            switch (n) {
            case 2: define_meaning(s, p, CMD_ASSIGN_INT, CELL(REGION_COUNT, r), global); break;
            case 3: define_meaning(s, p, CMD_ASSIGN_DIMEN, CELL(REGION_DIMENREG, r), global); break;
            case 4: define_meaning(s, p, CMD_ASSIGN_GLUE, CELL(REGION_SKIP, r), global); break;
            case 5: define_meaning(s, p, CMD_ASSIGN_MU_GLUE, CELL(REGION_MUSKIP, r), global); break;
            default: define_meaning(s, p, CMD_ASSIGN_TOKS, CELL(REGION_TOKSREG, r), global); break;
            }
        }
        }
        break;
    }
    case CMD_READ_TO_CS: {
        long jj = s->cur_chr;
        scan_int(s);
        long n = s->cur_val;
        if (!scan_keyword(s, "to")) {
            print_err(s, "Missing `to' inserted");
            error_end(s);
        }
        get_r_token(s);
        NameId p = s->cur_cs;
        read_toks(s, n, p, global, jj == 1);
        break;
    }
    case CMD_TOKS_REGISTER: case CMD_ASSIGN_TOKS: {
        NameId q = s->cur_cs;
        Cell p;
        bool is_output;
        if (s->cur_cmd == CMD_TOKS_REGISTER) {
            long n = scan_register_num(s);
            p = CELL(REGION_TOKSREG, n);
        } else p = (Cell)s->cur_chr;
        is_output = p == CELL(REGION_TOKS, TOKS_OUTPUT);
        scan_optional_equals(s);
        do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
        if (s->cur_cmd != CAT_LEFT_BRACE) {
            if (s->cur_cmd == CMD_TOKS_REGISTER || s->cur_cmd == CMD_ASSIGN_TOKS) {
                Cell from;
                if (s->cur_cmd == CMD_TOKS_REGISTER) from = CELL(REGION_TOKSREG, scan_register_num(s));
                else from = (Cell)s->cur_chr;
                cell_assign(s, p, cell_get(s, from), global);
                break;
            }
        }
        back_input(s);
        s->cur_cs = q;
        TokList *l = scan_toks(s, false, false);
        if (l->length == 0) {
            toklist_release(l);
            cell_assign(s, p, 0, global);
        } else {
            if (is_output) {
                TokBuf *b = tb_new(s);
                tokbuf_push(b, TOK_CHAR(CAT_LEFT_BRACE, '{'));
                for (uint32_t i = 0; i < l->length; ++i) tokbuf_push(b, l->tokens[i]);
                tokbuf_push(b, TOK_CHAR(CAT_RIGHT_BRACE, '}'));
                toklist_release(l);
                l = toklist_from_buf(b);
                tb_free(s, b);
            }
            uint32_t index = toktab_intern(s, l);
            cell_assign_ex(s, p, index, global, true);
            toktab_drop_unheld(s, index);
        }
        break;
    }
    case CMD_ASSIGN_INT: {
        Cell p = (Cell)s->cur_chr;
        scan_optional_equals(s);
        scan_int(s);
        /* e-TeX's "end of file when ... is incomplete" warnings are not implemented: say so instead of ignoring them */
        if (p == CELL(REGION_INT, INT_TRACINGNESTING) && s->cur_val > 0)
            tex_unsupported(s, "\\tracingnesting above zero (the nesting warnings at the end of a file or group)");
        cell_assign(s, p, (Value)s->cur_val, global);
        break;
    }
    case CMD_ASSIGN_DIMEN: {
        Cell p = (Cell)s->cur_chr;
        scan_optional_equals(s);
        scan_normal_dimen(s);
        cell_assign(s, p, (Value)s->cur_val, global);
        break;
    }
    case CMD_ASSIGN_GLUE: case CMD_ASSIGN_MU_GLUE: {
        Cell p = (Cell)s->cur_chr;
        int n = s->cur_cmd;
        scan_optional_equals(s);
        scan_glue(s, n == CMD_ASSIGN_MU_GLUE ? MU_VAL : GLUE_VAL);
        cell_assign_ex(s, p, (Value)s->cur_val, global, s->glue_fresh && s->cur_val != 0);
        break;
    }
    case CMD_XETEX_CODE:
        xetex_assign(s, global);
        break;
    case CMD_DEF_CODE: {
        CellRegion region = (CellRegion)s->cur_chr;
        long n;
        switch (region) {
        case REGION_CATCODE: n = 15; break;
        case REGION_MATHCODE: n = 0100000; break;
        case REGION_SFCODE: n = 077777; break;
        case REGION_DELCODE: n = 077777777; break;
        default: n = max_char_code(s); break;
        }
        long c = scan_char_num(s);
        scan_optional_equals(s);
        scan_int(s);
        if ((s->cur_val < 0 && region != REGION_DELCODE) || s->cur_val > n) {
            print_err(s, "Invalid code (");
            print_int(s, s->cur_val);
            if (region != REGION_DELCODE) print_str(s, "), should be in the range 0..");
            else print_str(s, "), should be at most ");
            print_int(s, n);
            error_end(s);
            s->cur_val = 0;
        }
        if (s->unicode && region == REGION_MATHCODE) {
            s->cur_val = (long)math_code_store(c, math_code_from_tex(s->cur_val));
        }
        cell_assign(s, CELL(region, c), s->cur_val, global);
        break;
    }
    case CMD_DEF_FAMILY: {
        long p = s->cur_chr;
        long n = 0;
        if (s->unicode) {
            n = scan_math_fam(s);           /* XeTeX's 256 families */
        } else {
            n = scan_four_bit_int(s);
        }
        scan_optional_equals(s);
        scan_font_ident(s);
        cell_assign(s, CELL(REGION_FONTSEL, fontsel_family(n, p)), s->cur_val, global);
        break;
    }
    case CMD_REGISTER: case CMD_ARITH:
        do_register_command(s, global);
        break;
    case CMD_SET_AUX: alter_aux(s); break;
    case CMD_SET_PREV_GRAF: {
        scan_optional_equals(s);
        scan_int(s);
        if (s->cur_val < 0) {
            print_err(s, "Bad ");
            print_esc_lit(s, "prevgraf");
            print_str(s, " (");
            print_int(s, s->cur_val);
            print_char(s, ')');
            error_end(s);
        } else set_prev_graf(s, s->cur_val);
        break;
    }
    case CMD_SET_PAGE_DIMEN: {
        long c = s->cur_chr;
        scan_optional_equals(s);
        scan_normal_dimen(s);
        cell_set(s, CELL(REGION_PSEUDO, PS_PAGE_SO_FAR + c), s->cur_val, true);
        break;
    }
    case CMD_SET_PAGE_INT: alter_integer(s); break;
    case CMD_SET_BOX_DIMEN:
        alter_box_dimen(s);
        break;
    case CMD_SET_SHAPE: set_shape(s, global); break;
    case CMD_ASSIGN_FONT_DIMEN: {
        Cell c;
        bool ok = find_font_dimen(s, true, &c);
        scan_optional_equals(s);
        scan_normal_dimen(s);
        if (ok) cell_set(s, c, s->cur_val, true);
        break;
    }
    case CMD_ASSIGN_FONT_INT: {
        long n = s->cur_chr;
        scan_font_ident(s);
        long f = s->cur_val;
        if (n >= FIC_FIRST) { font_code_set(s, f, (int)n); break; }          /* \\lpcode and the other per-character tables */
        scan_optional_equals(s);
        scan_int(s);
        cell_set(s, FONTPAR_CELL(f, n == 0 ? FP_HYPHEN : FP_SKEW), s->cur_val, true);
        break;
    }
    case CMD_SET_INTERACTION:
        new_interaction(s, (int)s->cur_chr);
        break;
    case CMD_SET_BOX: {
        long n = scan_register_num(s);
        long ctx = (global ? GLOBAL_BOX_FLAG : BOX_FLAG) + n;
        scan_optional_equals(s);
        if (s->set_box_allowed) scan_box(s, ctx);
        else {
            print_err(s, "Improper ");
            print_esc_lit(s, "setbox");
            error_end(s);
        }
        break;
    }
    case CMD_HYPH_DATA:
        if (s->cur_chr == 1) new_patterns(s);
        else new_hyph_exceptions(s);
        break;
    default:
        tex_fatal(s, "This can't happen (prefix)");
    }
    /* Insert a token saved by \afterassignment, if any */
    if (s->have_after_token) {
        s->cur_tok = s->after_token;
        back_input(s);
        s->have_after_token = false;
    }
}

bool is_assignment_cmd(int cmd) {
    switch (cmd) {
    case CMD_TOKS_REGISTER: case CMD_ASSIGN_TOKS: case CMD_ASSIGN_INT: case CMD_ASSIGN_DIMEN:
    case CMD_ASSIGN_GLUE: case CMD_ASSIGN_MU_GLUE: case CMD_ASSIGN_FONT_DIMEN: case CMD_ASSIGN_FONT_INT:
    case CMD_SET_AUX: case CMD_SET_PREV_GRAF: case CMD_SET_PAGE_DIMEN: case CMD_SET_PAGE_INT:
    case CMD_SET_BOX_DIMEN: case CMD_SET_SHAPE: case CMD_DEF_CODE: case CMD_DEF_FAMILY: case CMD_SET_FONT:
    case CMD_REGISTER: case CMD_ARITH: case CMD_PREFIX: case CMD_LET: case CMD_SHORTHAND_DEF:
    case CMD_READ_TO_CS: case CMD_DEF: case CMD_SET_BOX: case CMD_HYPH_DATA: case CMD_SET_INTERACTION: case CMD_DEF_FONT:
    case CMD_XETEX_CODE:
        return true;
    default:
        return false;
    }
}

/* ---- \uppercase and \lowercase ---- */

static void shift_case(TexState *s) {
    CellRegion region = (CellRegion)s->cur_chr;
    TokList *l = scan_toks(s, false, false);
    TokBuf *b = tb_new(s);
    for (uint32_t i = 0; i < l->length; ++i) {
        Token t = l->tokens[i];
        if (TOK_IS_CS(t)) {
            NameId id = TOK_CS_ID(t);
            long active = name_active_char(&s->names, id);
            if (active >= 0) {
                long c2 = (long)cell_get(s, CELL(region, active));
                if (c2 != 0) t = TOK_CS(name_active(&s->names, (uint32_t)c2));
            }
        } else if (TOK_CAT(t) != 0) {
            long c2 = (long)cell_get(s, CELL(region, TOK_CODE(t)));
            if (c2 != 0) t = TOK_CHAR(TOK_CAT(t), c2);
        }
        tokbuf_push(b, t);
    }
    toklist_release(l);
    TokList *result = toklist_from_buf(b);
    tb_free(s, b);
    if (result->length) back_list(s, result); else toklist_release(result);
}

/* ---- the main loop ---- */

static void handle_right_brace(TexState *s) {
    switch (s->cur_group) {
    case SIMPLE_GROUP: unsave(s); break;
    case BOTTOM_LEVEL:
        print_err(s, "Too many }'s");
        error_end(s);
        break;
    case SEMI_SIMPLE_GROUP:
        print_err(s, "Extra }, or forgotten ");
        print_esc_lit(s, "endgroup");
        error_end(s);
        ++s->align_state;
        break;
    case HBOX_GROUP: case ADJUSTED_HBOX_GROUP: case VBOX_GROUP: case VTOP_GROUP: case INSERT_GROUP: case DISC_GROUP:
        handle_box_group_end(s);
        break;
    case OUTPUT_GROUP: output_group_end(s); break;
    case ALIGN_GROUP: align_group_end(s); break;
    case NO_ALIGN_GROUP: no_align_group_end(s); break;
    /* math (M6) */
    case MATH_GROUP: case VCENTER_GROUP: case MATH_CHOICE_GROUP: math_right_brace(s); break;
    case MATH_SHIFT_GROUP: case MATH_LEFT_GROUP: math_extra_right_brace(s); break;
    default: tex_fatal(s, "This can't happen (rightbrace)"); break;
    }
}

void off_save(TexState *s) {
    if (s->cur_group == BOTTOM_LEVEL) {
        print_err(s, "Extra ");
        print_cmd_chr(s, s->cur_cmd, s->cur_chr);
        error_end(s);
        return;
    }
    back_input(s);
    print_err(s, "Missing ");
    Token t;
    Token two[2];
    int count = 1;
    if (s->cur_group == SEMI_SIMPLE_GROUP) { t = TOK_CS(s->frozen_endgroup); print_esc_lit(s, "endgroup"); }
    else if (s->cur_group == MATH_SHIFT_GROUP) { t = TOK_CHAR(CAT_MATH_SHIFT, '$'); print_char(s, '$'); }
    else if (s->cur_group == MATH_LEFT_GROUP) {
        t = TOK_CS(s->frozen_right);
        two[1] = TOK_CHAR(CAT_OTHER, '.');
        count = 2;
        print_esc_lit(s, "right.");
    }
    else { t = TOK_CHAR(CAT_RIGHT_BRACE, '}'); print_char(s, '}'); }
    print_str(s, " inserted");
    two[0] = t;
    ins_list(s, toklist_new(two, (uint32_t)count));
    error_end(s);
}

static bool its_all_over(TexState *s) {
    if (s->mode > 0) return its_all_over_page(s);
    print_err(s, "You can't use `");
    print_cmd_chr(s, s->cur_cmd, s->cur_chr);
    print_str(s, "' in ");
    print_mode(s, s->mode);
    error_end(s);
    return false;
}

void normal_paragraph(TexState *s) {
    if (int_par(s, INT_LOOSENESS) != 0) cell_assign(s, CELL(REGION_INT, INT_LOOSENESS), 0, false);
    if ((Value)cell_get(s, CELL(REGION_DIMEN, DIMEN_HANGINDENT)) != 0) cell_assign(s, CELL(REGION_DIMEN, DIMEN_HANGINDENT), 0, false);
    if (int_par(s, INT_HANGAFTER) != 1) cell_assign(s, CELL(REGION_INT, INT_HANGAFTER), 1, false);
    if (cell_get(s, CELL(REGION_PSEUDO, PS_PARSHAPE)) != 0) cell_assign(s, CELL(REGION_PSEUDO, PS_PARSHAPE), 0, false);
    if (s->etex_mode && cell_get(s, CELL(REGION_PSEUDO, PS_INTERLINEPENALTIES)) != 0)
        cell_assign(s, CELL(REGION_PSEUDO, PS_INTERLINEPENALTIES), 0, false);
}

/* tex.web's store_fmt_file, for what the log shows of it. */
void format_dump(TexState *s) {
    if (s->group_depth > 0) {
        print_err(s, "You can't dump inside a group");
        tex_fatal(s, "`{...\\dump}' is a no-no.");
    }
    if (!s->fmt_path) tex_unsupported(s, "\\dump in a document (it makes a format; run with --ini)");
    /* TeX packs the hyphenation trie here: \patterns is "too late" afterwards */
    cell_set(s, CELL(REGION_PSEUDO, PS_TRIE_READY), 1, true);
    print_nl(s, "Beginning to dump on file ");
    print_str(s, s->fmt_path);
    print_nl(s, " (preloaded format=");
    print_str(s, s->jobname);
    print_char(s, ' ');
    print_int(s, (long)cell_get(s, CELL(REGION_INT, INT_YEAR)));
    print_char(s, '.');
    print_int(s, (long)cell_get(s, CELL(REGION_INT, INT_MONTH)));
    print_char(s, '.');
    print_int(s, (long)cell_get(s, CELL(REGION_INT, INT_DAY)));
    print_char(s, ')');
    long fonts = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONT_PTR));
    for (long k = 0; k <= fonts; ++k) {
        long f = k == 0 ? 0 : (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_ORDER + k));
        print_nl(s, "\\font");
        print_font_id(s, f);
        print_char(s, '=');
        const Font *ft = font_of(s, f);
        print_str(s, ft->area);
        print_str(s, ft->name);
        if (ft->size != ft->dsize) { print_str(s, " at "); print_scaled(s, ft->size); print_str(s, "pt"); }
    }
    print_ln(s);
    size_t mlen;
    uint8_t *manifest = fmt_manifest_bytes(s, &mlen);
    const char *err = fmt_save(s, s->fmt_path, manifest, mlen, s->fmt_build_id ? s->fmt_build_id : "");
    free(manifest);
    if (err) tex_unsupported(s, "writing the format: %s", err);
}

void final_cleanup(TexState *s) {
    long c = s->cur_chr;
    s->unit_reads_history = true;
    if (c != 1) cell_set(s, CELL(REGION_INT, INT_NEWLINECHAR), -1, true);     /* tex.web: not when a format is dumped */
    while (s->input_length) {
        InputLevel *level = &s->input[s->input_length - 1];
        if (level->kind == LV_TOKENS) end_token_list(s);
        else {
            if (level->name_code >= 19 || level->name_code == 20) { }
            mouth_pop_file(s);
        }
    }
    while (s->open_parens > 0) { print_str(s, " )"); --s->open_parens; }
    if (s->group_depth > 0) {
        print_nl(s, "(");
        print_esc_lit(s, "end occurred ");
        print_str(s, "inside a group at level ");
        print_int(s, s->group_depth);
        print_char(s, ')');
        if (s->etex_mode) show_save_groups(s);
    }
    rec_note_cond_read(s, true);               /* (the conditionals still open are reported: record.c, 5.49) */
    while (s->cond_length > 0) {
        print_nl(s, "(");
        print_esc_lit(s, "end occurred ");
        print_str(s, "when ");
        print_cmd_chr(s, CMD_IF_TEST, s->cur_if);
        if (s->if_line != 0) {
            s->unit_uses_line = true;
            print_str(s, " on line ");
            print_int(s, s->if_line);
        }
        print_str(s, " was incomplete)");
        pop_cond(s);
    }
    if (s->history != HISTORY_SPOTLESS && (s->history == HISTORY_WARNING || INTERACTION(s) < ERROR_STOP_MODE) && INTERACTION(s) != BATCH_MODE) {
        /* "(see the transcript file ...)" goes to the terminal only, but it leaves the terminal
         * column behind, which changes what the next print_nl does to the log. */
        s->term_only = true;
        print_nl(s, "(see the transcript file for additional information)");
        s->term_only = false;
    }
    if (c == 1 && s->cur_cmd == CMD_STOP) format_dump(s);
}

#define NODE_MEMORY_LIMIT 1500000L

/* Runs an output routine that the page builder has just started, to its end (a replayed unit whose page phase runs again, record.c). */
void run_output_routine(TexState *s);

/* \ignorespaces in outer vertical mode leaves the spaces to the main loop (roadmap 5.74). TeX's \ignorespaces reads tokens, expanding
 * them, until one is not a space, and dispatches that one; the main loop reads tokens the same way (get_x_token), and in vertical mode
 * a space does nothing, so the two differ only where \tracingcommands shows the spaces the main loop takes. Leaving the reading to the
 * main loop lets a checkpoint be taken at the end of the line: LaTeX's \begin{document}, \section and \item end in \ignorespaces,
 * which would otherwise read the first token of the next line, and the unit would go on into it. Not in a main loop run for an output
 * routine (mc_nested), which ends at the outer level. */
static bool ignore_spaces_in_loop(TexState *s) {
    if (s->mode != VMODE_ID || s->nest_len != 1 || s->mc_nested) {
        return false;
    }
    return int_par(s, INT_TRACINGCOMMANDS) <= 0;
}

/* \ignorespaces in the empty list of the outer paragraph (after a display: LaTeX's \] and \end{equation} end in it) leaves the spaces
 * to the main loop too (roadmap 5.89), which drops them (s->para_ignoring) until another token comes, and takes a checkpoint at the end
 * of the line meanwhile. The loop does what TeX's does: get_x_token, no trace for a space, and the first other token is dispatched
 * (and traced) as \ignorespaces would dispatch it. */
static bool ignore_spaces_in_paragraph(TexState *s) {
    if (s->mode != HMODE_ID || s->nest_len != 2 || s->mc_nested) {
        return false;
    }
    return CURF(s)->list.count == 0;
}

void main_control(TexState *s) {
    bool have_token = false;
    bool cancel_boundary = false;
    while (!s->ended) {
        if (s->mc_nested && !have_token && s->nest_len == 1 && !cell_peek(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE))) break;
        if (s->rec && !have_token && mouth_boundary_possible(s) && mouth_boundary(s) && rec_checkpoint(s)) break;
        if (s->rec && !have_token && (s->loop_pars > 0 || s->unit_calls >= LOOP_CALLS) && rec_loop_checkpoint(s)) break;
        if (s->check_refs) toktab_check(s);
        /* TeX's main memory holds 5,000,000 words and a runaway document (\everypar{\par} before a letter,
         * say) ends when it is full. Nodes here are not words, so this is an approximation by count: it
         * stops the same runaways, not at the same moment. Checked between commands, where nothing is
         * half built outside the nest. */
        if (node_memory_measure(s) > s->node_check_floor) {
            /* the units a kept build replaced hold nodes until they are freed after the reply (record.c, 5.64): they go now, and
             * the test is made again, so that the count is made where it would be made without them */
            rec_free_replaced(s);
            if (node_memory_measure(s) > s->node_check_floor && node_memory_exhausted(s, NODE_MEMORY_LIMIT)) {
                overflow(s, "main memory size", 5000000);
            }
        }
        if (!have_token) {
            s->boundary_ok = true;
            s->draft_fetch = s->draft;
            get_x_token(s);
            s->boundary_ok = false;
            if (s->ended) {
                break;                  /* (a checkpoint at the start of a file ended the build by replaying the rest) */
            }
        }
        have_token = false;
        if (s->para_ignoring) {
            if (s->cur_cmd == CAT_SPACER) {
                continue;
            }
            s->para_ignoring = false;
        }
        if (s->cur_cmd == CMD_RELAX && s->cur_chr == DRAFT_MARK_FLAG) {
            draft_mark(s, s->draft_name);
            continue;
        }
        if (int_par(s, INT_TRACINGCOMMANDS) > 0) show_cur_cmd_chr(s);
        int cmd = s->cur_cmd;
        int am = abs(s->mode);
        if (is_assignment_cmd(cmd)) { prefixed_command(s); continue; }
        if (math_command(s, cmd, am)) continue;         /* math.c: every command that depends on math mode or only exists there */
        switch (cmd) {
        case CAT_LETTER: case CAT_OTHER: case CMD_CHAR_GIVEN: case CMD_CHAR_NUM:
            if (am == VMODE_ID) { back_to_paragraph(s); break; }
            uint32_t first_col = sync_token_col(s);         /* (of \\char, before its number: cursor sync, 5.91) */
            if (cmd == CMD_CHAR_NUM) { scan_char_num(s); s->cur_chr = s->cur_val; }
            have_token = hmode_chars(s, cancel_boundary, first_col);
            cancel_boundary = false;
            break;
        case CAT_SPACER:
            if (am == HMODE_ID) {
                if (CURF(s)->space_factor == 1000) append_normal_space(s); else app_space(s);
            }
            break;
        case CMD_EX_SPACE:
            if (am == VMODE_ID) back_to_paragraph(s); else append_normal_space(s);
            break;
        case CMD_START_PAR:
            if (am == VMODE_ID) new_graf(s, s->cur_chr > 0);
            else if (s->cur_chr != 2) indent_in_hmode(s);        /* (\\quitvmode does nothing outside vertical mode) */
            break;
        case CMD_RELAX:
            break;
        case CMD_NO_BOUNDARY:
            if (am == VMODE_ID) back_to_paragraph(s);
            else if (am == HMODE_ID) {
                s->draft_fetch = s->draft;
                get_x_token(s);
                if (is_char_cmd(s->cur_cmd) || s->cur_cmd == CMD_CHAR_NUM) cancel_boundary = true;
                have_token = true;
            }
            break;
        case CMD_PAR_END:
            if (am == VMODE_ID) { normal_paragraph(s); if (s->mode > 0) page_build(s); }
            else if (am == HMODE_ID) {
                if (s->align_state < 0) off_save(s);
                end_graf(s);
                if (s->mode == VMODE_ID) page_build(s);
            } else insert_dollar_sign(s);
            break;
        case CAT_LEFT_BRACE:
            new_save_level(s, SIMPLE_GROUP);
            break;
        case CAT_RIGHT_BRACE:
            handle_right_brace(s);
            break;
        case CMD_BEGIN_GROUP:
            new_save_level(s, SEMI_SIMPLE_GROUP);
            break;
        case CMD_END_GROUP:
            if (s->cur_group == SEMI_SIMPLE_GROUP) unsave(s); else off_save(s);
            break;
        case CMD_IGNORE_SPACES:
            if (ignore_spaces_in_loop(s)) {
                break;
            }
            if (ignore_spaces_in_paragraph(s)) {
                s->para_ignoring = true;
                break;
            }
            do {
                s->draft_fetch = s->draft;
                get_x_token(s);
            } while (s->cur_cmd == CAT_SPACER);
            have_token = true;
            break;
        case CMD_STOP:
            if (am == VMODE_ID) { if (its_all_over(s)) s->ended = true; }
            else if (am == HMODE_ID) head_for_vmode(s);
            else insert_dollar_sign(s);
            break;
        case CMD_AFTER_ASSIGNMENT:
            get_token(s);
            s->after_token = s->cur_tok;
            s->have_after_token = true;
            break;
        case CMD_AFTER_GROUP:
            get_token(s);
            save_for_after(s, s->cur_tok);
            break;
        case CMD_MESSAGE: issue_message(s); break;
        case CMD_SHOW: show_whatever(s); break;
        case CMD_CASE_SHIFT: shift_case(s); break;
        case CMD_IN_STREAM: open_close_in(s); break;
        case CMD_EXTENSION: do_extension(s); break;
        case CMD_XETEX_EXT: xetex_extension(s); break;
        case CMD_END_CS_NAME:
            print_err(s, "Extra ");
            print_esc_lit(s, "endcsname");
            error_end(s);
            break;
        case CAT_MAC_PARAM:
            report_illegal_case(s);
            break;
        case CAT_TAB_MARK: case CAT_CAR_RET:
            if (labs(s->align_state) > 2) {
                print_err(s, "Misplaced ");
                print_cmd_chr(s, s->cur_cmd, s->cur_chr);
                error_end(s);
            } else {
                back_input(s);
                if (s->align_state < 0) {
                    print_err(s, "Missing { inserted");
                    ++s->align_state;
                    s->cur_tok = TOK_CHAR(CAT_LEFT_BRACE, '{');
                } else {
                    print_err(s, "Missing } inserted");
                    --s->align_state;
                    s->cur_tok = TOK_CHAR(CAT_RIGHT_BRACE, '}');
                }
                ins_error_end(s);
            }
            break;
        /* alignments (M7) */
        case CMD_HALIGN:
            if (am == VMODE_ID) init_align(s);
            else if (am == HMODE_ID) head_for_vmode(s);
            else if (s->mode < 0) report_illegal_case(s);                /* privileged */
            else if (s->cur_group == MATH_SHIFT_GROUP) init_align(s);
            else off_save(s);
            break;
        case CMD_VALIGN:
            if (am == VMODE_ID) back_to_paragraph(s);
            else if (am == HMODE_ID) init_align(s);
            else insert_dollar_sign(s);
            break;
        case CMD_NO_ALIGN: no_align_error(s); break;
        case CMD_OMIT: omit_error(s); break;
        case CMD_ENDV:
            if (am == MMODE_ID) insert_dollar_sign(s); else do_endv(s);
            break;
        case CAT_SUP_MARK: case CAT_SUB_MARK:
            insert_dollar_sign(s);
            break;
        case CAT_MATH_SHIFT:
            back_to_paragraph(s);               /* only in vertical mode: math.c took the other modes */
            break;
        case CMD_HRULE:
            if (am == VMODE_ID) {
                tail_append(s, scan_rule_spec(s));
                set_prev_depth(s, -65536000L);
            } else if (am == HMODE_ID) head_for_vmode(s);
            else insert_dollar_sign(s);
            break;
        case CMD_VRULE:
            if (am == VMODE_ID) back_to_paragraph(s);
            else {
                tail_append(s, scan_rule_spec(s));
                if (am == HMODE_ID) CURF(s)->space_factor = 1000;
            }
            break;
        case CMD_HSKIP:
            if (am == VMODE_ID) back_to_paragraph(s); else append_glue(s);
            break;
        case CMD_VSKIP:
            if (am == VMODE_ID) append_glue(s);
            else if (am == HMODE_ID) head_for_vmode(s);
            else insert_dollar_sign(s);
            break;
        case CMD_KERN:
            append_kern(s);
            break;
        case CMD_HMOVE:
            if (am == VMODE_ID) {
                long t = s->cur_chr;
                scan_normal_dimen(s);
                scan_box(s, t == 0 ? s->cur_val : -s->cur_val);
            } else report_illegal_case(s);
            break;
        case CMD_VMOVE:
            if (am != VMODE_ID) {
                long t = s->cur_chr;
                scan_normal_dimen(s);
                scan_box(s, t == 0 ? s->cur_val : -s->cur_val);
            } else report_illegal_case(s);
            break;
        case CMD_LEADER_SHIP:
            scan_box(s, LEADER_FLAG - SUB_A_LEADERS + s->cur_chr);
            break;
        case CMD_MAKE_BOX:
            begin_box(s, 0);
            break;
        case CMD_BREAK_PENALTY:
            append_penalty(s);
            break;
        case CMD_REMOVE_ITEM:
            delete_last(s);
            break;
        case CMD_UN_HBOX:
            if (am == VMODE_ID) back_to_paragraph(s); else unpackage(s);
            break;
        case CMD_UN_VBOX:
            if (am == VMODE_ID) unpackage(s);
            else if (am == HMODE_ID) head_for_vmode(s);
            else insert_dollar_sign(s);
            break;
        case CMD_MARK:
            make_mark(s);
            break;
        case CMD_INSERT:
            begin_insert_or_adjust(s);
            break;
        case CMD_VADJUST:
            if (am == VMODE_ID) report_illegal_case(s); else begin_insert_or_adjust(s);
            break;
        case CMD_ITAL_CORR:
            if (am == VMODE_ID) report_illegal_case(s);
            else if (am == HMODE_ID) append_italic_correction(s);
            else tail_append(s, new_kern_node(s, 0, SUB_NORMAL));
            break;
        case CMD_ACCENT:
            if (am == VMODE_ID) back_to_paragraph(s);
            else make_accent(s);
            break;
        case CMD_DISCRETIONARY:
            if (am == VMODE_ID) back_to_paragraph(s); else append_discretionary(s);
            break;
        case CMD_LAST_ITEM:
            report_illegal_case(s);
            break;
        case CMD_MATH_GIVEN:
        case CMD_XETEX_MATH_GIVEN:
        case CMD_XETEX_MATH_CHAR:
            insert_dollar_sign(s);
            break;
        case CMD_UNIMPLEMENTED: {
            const char *name = prim_name(CMD_UNIMPLEMENTED, s->cur_chr);
            if (s->census) { char key[96]; snprintf(key, sizeof key, "primitive \\%s", name); census_note(s, key); break; }
            tex_unsupported(s, "primitive \\%s", name);
            break;
        }
        default:
            tex_fatal(s, "This can't happen (main_control)");
        }
    }
}

void run_output_routine(TexState *s) {
    bool saved = s->mc_nested;
    s->mc_nested = true;
    main_control(s);
    s->mc_nested = saved;
}
