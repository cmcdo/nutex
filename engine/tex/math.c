/* Math mode: entering and leaving it, building math lists out of noads, and displays (tex.web parts 48 and 49 with
 * e-TeX's \middle). The conversion of a finished list to a horizontal list is in mlist.c.
 *
 * What TeX keeps on the save stack under a math group (saved(0) and saved(-1)) is kept in the nest level of the group,
 * as the box contexts are (roadmap 5.11 item 2): `target` and `target_field` name the noad field a {...} group fills,
 * `saved_num` is the number of the \mathchoice alternative being scanned or the kind of equation number. The nest is
 * transient (no checkpoint is inside a formula), so none of this crosses a unit. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <stdlib.h>
#include <string.h>

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
static int32_t half(int32_t x) { return (x & 1) ? (int32_t)((x + 1) / 2) : x / 2; }

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }

#define INF_PENALTY 10000
#define VAR_CLASS 7                 /* a math code of class 7 takes the family \fam when \fam is a family */
#define IGNORE_DEPTH (-65536000L)

NodeVec math_to_hlist(TexState *s, NodeList *mlist, int style, bool penalties, MathCols *cols);
int math_fonts_status(TexState *s);
long math_quad_text(TexState *s);

/* ---- noad construction ---- */

static Node *new_noad(TexState *s) { return new_noad_node(&s->nodes, N_ORD); }

static NoadField *field_of(Node *n, int which) {
    return which == 0 ? &n->noad->nucleus : which == 1 ? &n->noad->supscr : &n->noad->subscr;
}

/* Whether \fam is a family: 0..15, or 0..255 in a Unicode document (XeTeX's families) */
static bool fam_in_range(TexState *s) {
    long f = int_par(s, INT_FAM);
    long families = 16;
    if (s->unicode) {
        families = 256;
    }
    return f >= 0 && f < families;
}

static void push_math(TexState *s, int group) {
    push_nest(s, -MMODE_ID);
    CURF(s)->group = group;
    new_save_level(s, group);
}

static void begin_math_tokens(TexState *s, int which) {
    uint32_t l = (uint32_t)cell_get(s, CELL(REGION_TOKS, which));
    if (l) begin_token_list(s, toklist_retain(toktab_get(s, l)), which == TOKS_EVERYDISPLAY ? TT_EVERY_DISPLAY : TT_EVERY_MATH);
}

/* the list of the current level as a finished mlist, with p (a noad or node, or NULL) appended; the level is popped.
 * A generalized fraction in progress is completed first (tex.web's fin_mlist with e-TeX's \middle). */
static NodeList *fin_mlist(TexState *s, Node *p) {
    NestFrame *f = CURF(s);
    NodeList *q;
    if (f->incompleat) {
        Node *inc = f->incompleat;
        Noad *d = inc->noad;
        d->subscr.type = MF_SUB_MLIST;
        d->subscr.list = nv_freeze(&f->list);
        if (!p) {
            Node *one = inc;
            q = nodelist_from_nodes(&one, 1);
            f->incompleat = NULL;
        } else {
            NodeList *num = d->supscr.list;
            if (!num || num->items[0]->type != N_LEFT || !f->delim_ptr) tex_fatal(s, "This can't happen (right)");
            NodeVec all = {0};
            nv_append_list(&all, num);
            size_t at = 0;
            while (at < all.count && all.items[at] != f->delim_ptr) ++at;
            if (at == all.count) tex_fatal(s, "This can't happen (right)");
            NodeVec rest = {0};
            for (size_t i = at + 1; i < all.count; ++i) nv_push(&rest, all.items[i]);
            all.count = at + 1;
            nodelist_release(d->supscr.list);
            d->supscr.list = nv_freeze(&rest);
            nv_free(&rest);
            nv_push(&all, inc);
            f->incompleat = NULL;
            nv_push(&all, p);
            q = nv_freeze(&all);
            nv_free(&all);
        }
    } else {
        if (p) nv_push(&f->list, p);
        q = nv_freeze(&f->list);
    }
    pop_nest(s);
    return q;
}

static void flush_math(TexState *s) {
    NestFrame *f = CURF(s);
    nv_clear(&f->list);
    node_release(f->incompleat);
    f->incompleat = NULL;
}

/* ---- scanning a math field ---- */

/* The math lists take math codes in XeTeX's form (tex.h, XMATH_*), as XeTeX does: a class, a family of 0..255 and a character of
 * 0..0x10FFFF. TeX's 15-bit codes (of \mathchar, \mathchardef, \delimiter, and every \mathcode of a pdfTeX document) are taken
 * apart into it, so a pdfTeX document's families stay 0..15 and its characters 0..255. */
static long math_code_of(TexState *s, long c) {
    Value stored = cell_get(s, CELL(REGION_MATHCODE, c));
    if (!s->unicode) {
        return math_code_from_tex((long)stored);
    }
    return math_code_load(c, stored);
}

static bool math_code_active(long code) {
    return XMATH_CHAR(code) == XMATH_ACTIVE;
}

/* A noad field holding the math character of `code`: a class-7 code takes \fam when that is a family */
static void set_math_field(TexState *s, NoadField *f, long code) {
    f->type = MF_MATH_CHAR;
    f->chr = (uint32_t)XMATH_CHAR(code);
    if (XMATH_CLASS(code) == VAR_CLASS && fam_in_range(s)) {
        f->fam = (uint8_t)int_par(s, INT_FAM);
    } else {
        f->fam = (uint8_t)XMATH_FAM(code);
    }
}

static void treat_as_active(TexState *s, long chr) {
    NameId id = name_active(&s->names, (uint32_t)chr);
    Value m = cell_get(s, CELL(REGION_MEANING, id));
    s->cur_cs = id;
    s->cur_cmd = MEANING_CMD(m);
    s->cur_chr = (long)MEANING_OPERAND(m);
    s->cur_tok = TOK_CS(id);
    x_token(s);
    back_input(s);
}

static void get_nonblank_nonrelax(TexState *s) {
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
}

/* The math character of \delimiter (its small variant) or of XeTeX's \Udelimiter <class> <family> <character>, cur_chr 1 */
static long delimiter_math_code(TexState *s) {
    if (s->cur_chr == 1) {
        long cls = scan_math_class(s);
        long fam = scan_math_fam(s);
        long chr = scan_usv(s);
        return XMATH_MAKE(cls, fam, chr);
    }
    scan_twenty_seven_bit_int(s);
    return math_code_from_tex(s->cur_val / 010000);
}

/* scan_math(p): fill the field `which` of noad `n` with the next math character or {subformula} */
static void scan_math(TexState *s, Node *n, int which) {
    long c;
restart:
    get_nonblank_nonrelax(s);
reswitch:
    switch (s->cur_cmd) {
    case CAT_LETTER: case CAT_OTHER: case CMD_CHAR_GIVEN:
        c = math_code_of(s, s->cur_chr);
        if (math_code_active(c)) {
            treat_as_active(s, s->cur_chr);
            goto restart;
        }
        break;
    case CMD_CHAR_NUM:
        scan_char_num(s);
        s->cur_chr = s->cur_val;
        s->cur_cmd = CMD_CHAR_GIVEN;
        goto reswitch;
    case CMD_MATH_CHAR_NUM:
        scan_fifteen_bit_int(s);
        c = math_code_from_tex(s->cur_val);
        break;
    case CMD_MATH_GIVEN: c = math_code_from_tex(s->cur_chr); break;
    case CMD_XETEX_MATH_GIVEN: c = s->cur_chr; break;
    case CMD_XETEX_MATH_CHAR: c = xetex_math_char(s, s->cur_chr == 1); break;
    case CMD_DELIM_NUM:
        c = delimiter_math_code(s);
        break;
    default:
        /* Scan a subformula enclosed in braces and return */
        back_input(s);
        scan_left_brace(s);
        push_math(s, MATH_GROUP);
        CURF(s)->target = n;
        CURF(s)->target_field = which;
        return;
    }
    set_math_field(s, field_of(n, which), c);
}

/* set_math_char: a noad for the math code c (XeTeX's form), or the character as an active one */
static void set_math_char(TexState *s, long c) {
    if (math_code_active(c)) {
        treat_as_active(s, s->cur_chr);
        return;
    }
    Node *p = new_noad(s);
    p->noad->col = sync_token_col(s);           /* (cursor sync, 5.91) */
    set_math_field(s, &p->noad->nucleus, c);
    if (XMATH_CLASS(c) == VAR_CLASS) {
        p->type = N_ORD;
    } else {
        p->type = (uint8_t)(N_ORD + XMATH_CLASS(c));
    }
    tail_append(s, p);
}

/* XeTeX's extended delimiter code of \Uradical <family> <character> and \Udelimiter <class> <family> <character> (the class is
 * read and dropped) */
static long scan_extended_delimiter(TexState *s, bool with_class) {
    if (with_class) {
        scan_math_class(s);
    }
    long fam = scan_math_fam(s);
    long chr = scan_usv(s);
    return XDEL_FLAG + fam * 0x200000 + chr;
}

static void scan_delimiter(TexState *s, Delim *d, bool r) {
    if (r) {
        if (s->cur_chr == 1) {
            s->cur_val = scan_extended_delimiter(s, false);
        } else {
            scan_twenty_seven_bit_int(s);
        }
    } else {
        get_nonblank_nonrelax(s);
        switch (s->cur_cmd) {
        case CAT_LETTER: case CAT_OTHER: s->cur_val = (long)cell_get(s, CELL(REGION_DELCODE, s->cur_chr)); break;
        case CMD_DELIM_NUM:
            if (s->cur_chr == 1) {
                s->cur_val = scan_extended_delimiter(s, true);
            } else {
                scan_twenty_seven_bit_int(s);
            }
            break;
        default: s->cur_val = -1; break;
        }
    }
    if (s->cur_val < 0) {
        print_err(s, "Missing delimiter (. inserted)");
        back_error_end(s);
        s->cur_val = 0;
    }
    long v = s->cur_val;
    if (s->unicode && v >= XDEL_FLAG) {
        /* XeTeX: an extended delimiter code (\Udelcode), of one size only */
        d->sfam = (uint8_t)((v / 0x200000) % 0x100);
        d->schr = (uint32_t)(v % 0x200000);
        d->lfam = 0;
        d->lchr = 0;
        return;
    }
    d->sfam = (uint8_t)((v / 04000000) % 16);
    d->schr = (uint32_t)((v / 010000) % 256);
    d->lfam = (uint8_t)((v / 256) % 16);
    d->lchr = (uint32_t)(v % 256);
}

/* ---- the commands ---- */

static void math_limit_switch(TexState *s) {
    Node *t = tail_node(s);
    if (t && t->type == N_OP) {
        t->subtype = (uint8_t)s->cur_chr;
        return;
    }
    print_err(s, "Limit controls must follow a math operator");
    error_end(s);
}

static void math_radical(TexState *s) {
    Node *t = new_noad(s);
    t->type = N_RADICAL;
    tail_append(s, t);
    scan_delimiter(s, &t->noad->ldel, true);
    scan_math(s, t, 0);
}

static void math_ac(TexState *s) {
    if (s->cur_cmd == CMD_ACCENT) {
        print_err(s, "Please use ");
        print_esc_lit(s, "mathaccent");
        print_str(s, " for accents in math mode");
        error_end(s);
    }
    Node *t = new_noad(s);
    t->type = N_ACCENT;
    tail_append(s, t);
    if (s->cur_chr == 1) {
        /* XeTeX's \Umathaccent [fixed | bottom [fixed]] <class> <family> <character> */
        if (scan_keyword(s, "fixed")) {
            t->subtype = ACCENT_FIXED;
        } else if (scan_keyword(s, "bottom")) {
            if (scan_keyword(s, "fixed")) {
                t->subtype = ACCENT_BOTTOM + ACCENT_FIXED;
            } else {
                t->subtype = ACCENT_BOTTOM;
            }
        }
        long cls = scan_math_class(s);
        long fam = scan_math_fam(s);
        long chr = scan_usv(s);
        set_math_field(s, &t->noad->accent, XMATH_MAKE(cls, fam, chr));
    } else {
        scan_fifteen_bit_int(s);
        set_math_field(s, &t->noad->accent, math_code_from_tex(s->cur_val));
    }
    scan_math(s, t, 0);
}

static void append_choices(TexState *s) {
    Node *t = new_noad_node(&s->nodes, N_CHOICE);
    tail_append(s, t);
    push_math(s, MATH_CHOICE_GROUP);
    CURF(s)->saved_num = 0;
    scan_left_brace(s);
}

static void build_choices(TexState *s) {
    unsave(s);
    long k = CURF(s)->saved_num;
    NodeList *p = fin_mlist(s, NULL);
    Node *t = tail_node(s);
    if (!t || t->type != N_CHOICE) tex_fatal(s, "This can't happen (choices)");
    t->noad->choice[k] = p;
    if (k == 3) return;
    push_math(s, MATH_CHOICE_GROUP);
    CURF(s)->saved_num = k + 1;
    scan_left_brace(s);
}

static void sub_sup(TexState *s) {
    int t = MF_EMPTY;
    Node *n = NULL;
    int which = 0;
    Node *tail = tail_node(s);
    if (tail && tail->type >= N_ORD && tail->type < N_LEFT) {
        n = tail;
        which = s->cur_cmd == CAT_SUP_MARK ? 1 : 2;
        t = field_of(n, which)->type;
    }
    if (!n || t != MF_EMPTY) {
        /* Insert a dummy noad to be sub/superscripted */
        n = new_noad(s);
        tail_append(s, n);
        which = s->cur_cmd == CAT_SUP_MARK ? 1 : 2;
        if (t != MF_EMPTY) {
            print_err(s, s->cur_cmd == CAT_SUP_MARK ? "Double superscript" : "Double subscript");
            error_end(s);
        }
    }
    scan_math(s, n, which);
}

static void math_fraction(TexState *s) {
    int c = (int)s->cur_chr;
    NestFrame *f = CURF(s);
    if (f->incompleat) {
        /* Ignore the fraction operation and complain about this ambiguous case */
        Delim junk;
        if (c >= 3) { scan_delimiter(s, &junk, false); scan_delimiter(s, &junk, false); }
        if (c % 3 == 0) scan_normal_dimen(s);
        print_err(s, "Ambiguous; you need another { and }");
        error_end(s);
        return;
    }
    Node *inc = new_noad(s);
    inc->type = N_FRACTION;
    inc->subtype = SUB_NORMAL;
    inc->noad->supscr.type = MF_SUB_MLIST;
    inc->noad->supscr.list = nv_freeze(&f->list);
    f->incompleat = inc;
    if (c >= 3) {
        scan_delimiter(s, &inc->noad->ldel, false);
        scan_delimiter(s, &inc->noad->rdel, false);
    }
    switch (c % 3) {
    case 0:
        scan_normal_dimen(s);
        inc->noad->thickness = (int32_t)s->cur_val;
        break;
    case 1: inc->noad->thickness = (int32_t)DEFAULT_CODE; break;
    case 2: inc->noad->thickness = 0; break;
    }
}

static void math_left_right(TexState *s) {
    int t = (int)s->cur_chr;
    if (t != N_LEFT && s->cur_group != MATH_LEFT_GROUP) {
        /* Try to recover from mismatched \right */
        if (s->cur_group == MATH_SHIFT_GROUP) {
            Delim junk;
            scan_delimiter(s, &junk, false);
            print_err(s, "Extra ");
            print_esc_lit(s, t == MIDDLE_NOAD ? "middle" : "right");
            error_end(s);
        } else off_save(s);
        return;
    }
    Node *p = new_noad(s);
    p->type = (uint8_t)t;
    scan_delimiter(s, &p->noad->ldel, false);
    if (t == MIDDLE_NOAD) { p->type = N_RIGHT; p->subtype = MIDDLE_NOAD; }
    NodeList *q;
    if (t == N_LEFT) {
        Node *one = p;
        node_retain(p);
        q = nodelist_from_nodes(&one, 1);
        node_release(p);                    /* the list holds it; p stays valid as a borrowed pointer */
    } else {
        node_retain(p);
        q = fin_mlist(s, p);
        unsave(s);
        node_release(p);
    }
    if (t != N_RIGHT) {
        push_math(s, MATH_LEFT_GROUP);
        nv_append_list(&CURF(s)->list, q);
        nodelist_release(q);
        CURF(s)->delim_ptr = p;
    } else {
        Node *inner = new_noad(s);
        inner->type = N_INNER;
        inner->noad->nucleus.type = MF_SUB_MLIST;
        inner->noad->nucleus.list = q;
        tail_append(s, inner);
    }
}

static void extra_right_brace(TexState *s) {
    print_err(s, "Extra }, or forgotten ");
    if (s->cur_group == MATH_SHIFT_GROUP) print_char(s, '$');
    else if (s->cur_group == MATH_LEFT_GROUP) print_esc_lit(s, "right");
    error_end(s);
    ++s->align_state;
}

/* The right brace of a math group, a \vcenter group or a \mathchoice group. */
void math_right_brace(TexState *s) {
    switch (s->cur_group) {
    case VCENTER_GROUP: {
        end_graf(s);
        unsave(s);
        NestFrame *f = CURF(s);
        Node *p = vpackage(s, &f->list, f->spec_dimen, (int)f->spec_code, MAX_DIMEN);
        pop_nest(s);
        Node *n = new_noad(s);
        n->type = N_VCENTER;
        n->noad->nucleus.type = MF_SUB_BOX;
        n->noad->nucleus.box = p;
        tail_append(s, n);
        break;
    }
    case MATH_CHOICE_GROUP: build_choices(s); break;
    case MATH_GROUP: {
        unsave(s);
        Node *tgt = CURF(s)->target;
        int fld = CURF(s)->target_field;
        NodeList *p = fin_mlist(s, NULL);
        NoadField *F = field_of(tgt, fld);
        noad_field_free(F);
        F->type = MF_SUB_MLIST;
        F->list = p;
        if (p && p->count == 1) {
            Node *q = p->items[0];
            if (q->type == N_ORD) {
                if (q->noad->subscr.type == MF_EMPTY && q->noad->supscr.type == MF_EMPTY) {
                    NoadField mv = q->noad->nucleus;
                    memset(&q->noad->nucleus, 0, sizeof q->noad->nucleus);
                    F->list = NULL;
                    nodelist_release(p);
                    *F = mv;
                }
            } else if (q->type == N_ACCENT && fld == 0) {
                NodeVec *L = &CURF(s)->list;
                Node *tail = L->count ? L->items[L->count - 1] : NULL;
                if (tail == tgt && tail->type == N_ORD) {
                    /* Replace the tail of the list by p */
                    node_retain(q);
                    L->items[L->count - 1] = q;
                    node_release(tgt);              /* frees the old tail and with it the list that held q */
                }
            }
        }
        break;
    }
    default: tex_fatal(s, "This can't happen (rightbrace)");
    }
}

void math_extra_right_brace(TexState *s) { extra_right_brace(s); }

/* ---- entering and leaving math ---- */

static bool check_text_math_fonts(TexState *s) {
    int st = math_fonts_status(s);
    if (st == 0) return false;
    if (st == 1) print_err(s, "Math formula deleted: Insufficient symbol fonts");
    else print_err(s, "Math formula deleted: Insufficient extension fonts");
    error_end(s);
    flush_math(s);
    return true;
}

static void check_dollar(TexState *s) {
    get_x_token(s);
    if (s->cur_cmd != CAT_MATH_SHIFT) {
        print_err(s, "Display math should end with $$");
        back_error_end(s);
    }
}

static Node *new_math_node(TexState *s, long w, int subtype) {
    Node *n = node_new(&s->nodes, N_MATH);
    n->width = (int32_t)w;
    n->subtype = (uint8_t)subtype;
    return n;
}

static void go_into_ordinary_math(TexState *s) {
    push_math(s, MATH_SHIFT_GROUP);
    cell_assign(s, CELL(REGION_INT, INT_FAM), -1, false);
    begin_math_tokens(s, TOKS_EVERYMATH);
}

static int32_t char_width_of(TexState *s, long f, int c) {
    const CharInfo *i = font_info_of(font_of(s, f), c);
    return i ? i->wd : 0;
}

void init_math(TexState *s) {
    get_token(s);                               /* get_x_token would fail on \ifmmode */
    if (!(s->cur_cmd == CAT_MATH_SHIFT && s->mode > 0)) {
        back_input(s);
        go_into_ordinary_math(s);
        return;
    }
    /* Go into display math mode */
    if (int_par(s, INT_TEXXETSTATE) > 0) tex_unsupported(s, "a display with \\TeXXeTstate above zero");
    long w, l, sh;
    if (CURF(s)->list.count == 0) {
        pop_nest(s);
        w = -MAX_DIMEN;
    } else {
        line_break(s, true);
        /* Calculate the natural width, w, by which the characters of the final line extend to the right of the reference point,
         * plus two ems; or set w:=max_dimen if the non-blank information on that line is affected by stretching or shrinking */
        Node *jb = s->just_box;
        if (!jb) tex_fatal(s, "This can't happen (display)");
        int32_t v = add32(jb->shift, (int32_t)(2 * (long)cell_get(s, FONTPAR_CELL(cur_font(s), 6))));
        int32_t ww = (int32_t)-MAX_DIMEN;
        const NodeList *list = jb->list;
        for (uint32_t i = 0; list && i < list->count; ++i) {
            const Node *p = list->items[i];
            int32_t d = 0;
            bool found = false;
            switch (p->type) {
            case N_CHAR: case N_LIGATURE: d = char_width_of(s, p->font, p->chr); found = true; break;
            case N_HLIST: case N_VLIST: case N_RULE: d = p->width; found = true; break;
            case N_KERN: case N_MATH: d = p->width; break;
            case N_WHATSIT:
                /* XeTeX: a native word or glyph is visible, with its width */
                if (native_has_width(p)) {
                    d = p->width;
                    found = true;
                }
                break;
            case N_GLUE: {
                GlueSpec g = glue_get(s, p->b);
                d = g.width;
                if (jb->glue_sign == GLUE_STRETCHING) {
                    if (jb->glue_order == g.stretch_order && g.stretch != 0) v = (int32_t)MAX_DIMEN;
                } else if (jb->glue_sign == GLUE_SHRINKING) {
                    if (jb->glue_order == g.shrink_order && g.shrink != 0) v = (int32_t)MAX_DIMEN;
                }
                if (p->subtype >= SUB_A_LEADERS) found = true;
                break;
            }
            default: break;
            }
            if (found) {
                if (v < MAX_DIMEN) { v = add32(v, d); ww = v; }
                else { ww = (int32_t)MAX_DIMEN; break; }
            } else if (v < MAX_DIMEN) v = add32(v, d);
        }
        w = ww;
        node_release(s->just_box);
        s->just_box = NULL;
    }
    /* Calculate the length, l, and the shift amount, s, of the display lines */
    {
        long pg = get_prev_graf(s);
        uint32_t shape = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_PARSHAPE));
        if (!shape) {
            long hang_indent = dimen_par(s, DIMEN_HANGINDENT), hang_after = int_par(s, INT_HANGAFTER);
            if (hang_indent != 0 && ((hang_after >= 0 && pg + 2 > hang_after) || (pg + 1 < -hang_after))) {
                l = dimen_par(s, DIMEN_HSIZE) - labs(hang_indent);
                sh = hang_indent > 0 ? hang_indent : 0;
            } else { l = dimen_par(s, DIMEN_HSIZE); sh = 0; }
        } else {
            const TokList *ps = toktab_get(s, shape);
            long n = (int32_t)ps->tokens[0];
            long idx = pg + 2 >= n ? 2 * n : 2 * (pg + 2);
            sh = (int32_t)ps->tokens[idx - 1];
            l = (int32_t)ps->tokens[idx];
        }
    }
    push_math(s, MATH_SHIFT_GROUP);
    CURF(s)->mode = MMODE_ID;
    s->mode = MMODE_ID;
    sync_list_begins(s, CURF(s));               /* (a display: its lines tag its box, roadmap 5.90) */
    cell_assign(s, CELL(REGION_INT, INT_FAM), -1, false);
    cell_assign(s, CELL(REGION_DIMEN, DIMEN_PREDISPLAYSIZE), (int32_t)w, false);
    if (s->etex_mode) cell_assign(s, CELL(REGION_INT, INT_PREDISPLAYDIRECTION), 0, false);
    cell_assign(s, CELL(REGION_DIMEN, DIMEN_DISPLAYWIDTH), (int32_t)l, false);
    cell_assign(s, CELL(REGION_DIMEN, DIMEN_DISPLAYINDENT), (int32_t)sh, false);
    begin_math_tokens(s, TOKS_EVERYDISPLAY);
    if (s->nest_len == 2) page_build(s);
}

static void start_eq_no(TexState *s) {
    long kind = s->cur_chr;
    go_into_ordinary_math(s);
    CURF(s)->saved_num = kind;
}

static void resume_after_display(TexState *s) {
    if (s->cur_group != MATH_SHIFT_GROUP) tex_fatal(s, "This can't happen (display)");
    unsave(s);
    set_prev_graf(s, get_prev_graf(s) + 3);
    push_nest(s, HMODE_ID);
    NestFrame *f = CURF(s);
    f->space_factor = 1000;
    f->clang = f->lang0 = cur_lang_value(s);
    f->l_hyf = norm_min(int_par(s, INT_LEFTHYPHENMIN));
    f->r_hyf = norm_min(int_par(s, INT_RIGHTHYPHENMIN));
    /* Scan an optional space */
    get_x_token(s);
    if (s->cur_cmd != CAT_SPACER) back_input(s);
    if (s->nest_len == 2) page_build(s);
}

static void app_display(TexState *s, Node *b, int32_t d) {
    b->shift = add32((int32_t)dimen_par(s, DIMEN_DISPLAYINDENT), d);
    b->hashed = false;
    append_to_vlist(s, b);
}

static void finish_display(TexState *s, NodeList *p, Node *a, bool l, bool danger, NodeSync *tags) {
    if (int_par(s, INT_PREDISPLAYDIRECTION) != 0) tex_unsupported(s, "\\predisplaydirection other than zero (TeXXeT displays)");
    NodeVec hl = math_to_hlist(s, p, 0, false, NULL);
    nodelist_release(p);
    AdjustLists adj = {{0}, {0}};
    Node *b = hpack(s, &hl, 0, ADDITIONAL, &adj);
    nv_free(&hl);
    int32_t w = b->width, z = (int32_t)dimen_par(s, DIMEN_DISPLAYWIDTH);
    int32_t e, q, d;
    if (!a || danger) { e = 0; q = 0; }
    else { e = a->width; q = add32(e, (int32_t)math_quad_text(s)); }
    bool first_is_glue = b->list && b->list->items[0]->type == N_GLUE;
    if (add32(w, q) > z) {
        /* Squeeze the equation as much as possible; if there is an equation number that should go on a separate line by
         * itself, set e:=0 */
        long shrink[4];
        for (int k = 0; k < 4; ++k) shrink[k] = s->hp_shrink[k];
        NodeVec lv = {0};
        if (b->list) nv_append_list(&lv, b->list);
        if (e != 0 && (sub32(w, (int32_t)shrink[0]) + q <= z || shrink[1] != 0 || shrink[2] != 0 || shrink[3] != 0)) {
            node_release(b);
            b = hpack(s, &lv, sub32(z, q), EXACTLY, NULL);
        } else {
            e = 0;
            if (w > z) {
                node_release(b);
                b = hpack(s, &lv, z, EXACTLY, NULL);
            }
        }
        nv_free(&lv);
        w = b->width;
    }
    b->subtype = 2;                             /* e-TeX's set_box_lr(b)(dlist): a display is never reversed */
    b->sync = tags;                             /* (the lines it was read from: cursor sync, 5.90) */
    b->hashed = false;
    /* Determine the displacement, d, of the left edge of the equation, with respect to the line size z, assuming l=false */
    d = half(sub32(z, w));
    if (e > 0 && d < 2 * e) {
        d = half(sub32(sub32(z, w), e));
        if (first_is_glue) d = 0;
    }
    /* Append the glue or equation number preceding the display */
    tail_append(s, new_penalty_node(s, int_par(s, INT_PREDISPLAYPENALTY)));
    int g1, g2;
    if (add32(d, (int32_t)0) + (int32_t)dimen_par(s, DIMEN_DISPLAYINDENT) <= (int32_t)dimen_par(s, DIMEN_PREDISPLAYSIZE) || l) {
        g1 = GLUE_ABOVEDISPLAYSKIP; g2 = GLUE_BELOWDISPLAYSKIP;
    } else {
        g1 = GLUE_ABOVEDISPLAYSHORTSKIP; g2 = GLUE_BELOWDISPLAYSHORTSKIP;
    }
    if (l && e == 0) {
        app_display(s, a, 0);
        tail_append(s, new_penalty_node(s, INF_PENALTY));
        a = NULL;
    } else tail_append(s, new_param_glue(s, g1));
    /* Append the display and perhaps also the equation number */
    if (e != 0) {
        Node *r = new_kern_node(s, sub32(sub32(sub32(z, w), e), d), SUB_NORMAL);
        NodeVec v = {0};
        if (l) { nv_push(&v, a); nv_push(&v, r); nv_push(&v, b); d = 0; }
        else { nv_push(&v, b); nv_push(&v, r); nv_push(&v, a); }
        a = NULL;
        b = hpack(s, &v, 0, ADDITIONAL, NULL);
        nv_free(&v);
    }
    adjust_append(s, &adj, true);
    app_display(s, b, d);
    /* Append the glue or equation number following the display */
    if (a && e == 0 && !l) {
        tail_append(s, new_penalty_node(s, INF_PENALTY));
        app_display(s, a, sub32(z, a->width));
        a = NULL;
        g2 = 0;
    }
    adjust_append(s, &adj, false);
    adjust_free(&adj);
    tail_append(s, new_penalty_node(s, int_par(s, INT_POSTDISPLAYPENALTY)));
    if (g2 > 0) tail_append(s, new_param_glue(s, g2));
    resume_after_display(s);
}

/* ---- alignments in displays (tex.web's init_align and fin_align for mmode) ---- */

/* Called by init_align with the display's math level current: "Improper \halign inside $$'s" when anything but the
 * alignment itself has been given, which is then deleted. */
void math_check_display_align(TexState *s) {
    NestFrame *f = CURF(s);
    if (f->list.count != 0 || f->incompleat) {
        print_err(s, "Improper ");
        print_esc_lit(s, "halign");
        print_str(s, " inside $$'s");
        error_end(s);
        flush_math(s);
    }
}

/* \prevdepth of the vertical list a display interrupts (nest[nest_ptr-2] once the alignment level is pushed) */
long math_enclosing_prev_depth(TexState *s) {
    size_t v = s->nest_len - 2;
    return v == 0 ? (long)cell_get(s, CELL(REGION_PSEUDO, PS_PREVDEPTH)) : s->nest[v].prev_depth;
}

/* The end of an alignment that is the whole display: fin_align has popped the alignment level and holds its rows. The
 * math level is current. The rows are taken over. */
void math_finish_display_align(TexState *s, NodeVec *rows, long pd, bool trailing_box) {
    do_assignments(s);
    if (s->cur_cmd != CAT_MATH_SHIFT) {
        print_err(s, "Missing $$ inserted");
        back_error_end(s);
    } else check_dollar(s);
    pop_nest(s);
    tail_append(s, new_penalty_node(s, int_par(s, INT_PREDISPLAYPENALTY)));
    tail_append(s, new_param_glue(s, GLUE_ABOVEDISPLAYSKIP));
    for (size_t i = 0; i < rows->count; ++i) tail_append(s, rows->items[i]);
    if (trailing_box && s->nest_len > 1) nest_add_trap(s);      /* (the outer list: the page builder's business, M8) */
    free(rows->items);
    rows->items = NULL;
    rows->count = rows->cap = 0;
    tail_append(s, new_penalty_node(s, int_par(s, INT_POSTDISPLAYPENALTY)));
    tail_append(s, new_param_glue(s, GLUE_BELOWDISPLAYSKIP));
    set_prev_depth(s, pd);
    resume_after_display(s);
}

void after_math(TexState *s) {
    bool danger = check_text_math_fonts(s), l = false;
    NodeSync *display_tags = sync_tags_of_display(s);  /* (only a display uses them: roadmap 5.90) */
    int m = CURF(s)->mode;
    long kind = CURF(s)->saved_num;
    NodeList *p = fin_mlist(s, NULL);
    Node *a = NULL;
    if (s->mode == -m) {
        /* end of equation number */
        check_dollar(s);
        NodeVec v = math_to_hlist(s, p, 2, false, NULL);
        nodelist_release(p);
        a = hpack(s, &v, 0, ADDITIONAL, NULL);
        a->subtype = 2;                         /* e-TeX's set_box_lr(a)(dlist) */
        nv_free(&v);
        unsave(s);
        l = kind == 1;
        danger = check_text_math_fonts(s);
        m = CURF(s)->mode;
        p = fin_mlist(s, NULL);
    }
    if (m < 0) {
        /* Finish math in text */
        tail_append(s, new_math_node(s, dimen_par(s, DIMEN_MATHSURROUND), 0));
        MathCols cols = {NULL, 0, 0};
        NodeVec v = math_to_hlist(s, p, 2, s->mode > 0, &cols);
        nodelist_release(p);
        uint32_t kc = 0;
        for (size_t i = 0; i < v.count; ++i) {
            tail_append(s, v.items[i]);
            if (kc < cols.n && cols.at[2 * kc] == i) {
                sync_col_set(s, (uint32_t)(CURF(s)->list.count - 1), cols.at[2 * kc + 1]);   /* (5.91) */
                kc += 1;
            }
        }
        free(cols.at);
        v.count = 0;
        nv_free(&v);
        tail_append(s, new_math_node(s, dimen_par(s, DIMEN_MATHSURROUND), 1));
        CURF(s)->space_factor = 1000;
        unsave(s);
        free(display_tags);
    } else {
        if (!a) check_dollar(s);
        finish_display(s, p, a, l, danger, display_tags);
    }
}

/* ---- the dispatch from main_control ---- */

static bool math_only_command(int cmd) {
    switch (cmd) {
    case CMD_MATH_CHAR_NUM: case CMD_DELIM_NUM: case CMD_MATH_COMP: case CMD_LIMIT_SWITCH: case CMD_ABOVE:
    case CMD_LEFT_RIGHT: case CMD_MATH_STYLE: case CMD_MATH_CHOICE: case CMD_NON_SCRIPT: case CMD_VCENTER:
    case CMD_MATH_ACCENT: case CMD_RADICAL: case CMD_MSKIP: case CMD_MKERN: case CMD_EQ_NO:
        return true;
    default: return false;
    }
}

/* Called by main_control before its own switch with the current command. Returns true when the command was dealt with here. */
bool math_command(TexState *s, int cmd, int am) {
    if (am != MMODE_ID) {
        if (cmd == CAT_MATH_SHIFT && am == HMODE_ID) { init_math(s); return true; }
        if (cmd == CMD_EQ_NO) { report_illegal_case(s); return true; }
        if (math_only_command(cmd)) { insert_dollar_sign(s); return true; }
        return false;
    }
    switch (cmd) {
    case CAT_LETTER: case CAT_OTHER: case CMD_CHAR_GIVEN:
        set_math_char(s, math_code_of(s, s->cur_chr));
        return true;
    case CMD_CHAR_NUM:
        scan_char_num(s);
        s->cur_chr = s->cur_val;
        set_math_char(s, math_code_of(s, s->cur_chr));
        return true;
    case CMD_MATH_CHAR_NUM:
        scan_fifteen_bit_int(s);
        set_math_char(s, math_code_from_tex(s->cur_val));
        return true;
    case CMD_MATH_GIVEN: set_math_char(s, math_code_from_tex(s->cur_chr)); return true;
    case CMD_XETEX_MATH_GIVEN: set_math_char(s, s->cur_chr); return true;
    case CMD_XETEX_MATH_CHAR: set_math_char(s, xetex_math_char(s, s->cur_chr == 1)); return true;
    case CMD_DELIM_NUM:
        set_math_char(s, delimiter_math_code(s));
        return true;
    case CAT_LEFT_BRACE: {
        Node *n = new_noad(s);
        tail_append(s, n);
        back_input(s);
        scan_math(s, n, 0);
        return true;
    }
    case CAT_SUP_MARK: case CAT_SUB_MARK: sub_sup(s); return true;
    case CAT_MATH_SHIFT:
        if (s->cur_group == MATH_SHIFT_GROUP) after_math(s); else off_save(s);
        return true;
    case CMD_MATH_COMP: {
        Node *n = new_noad(s);
        n->type = (uint8_t)s->cur_chr;
        tail_append(s, n);
        scan_math(s, n, 0);
        return true;
    }
    case CMD_LIMIT_SWITCH: math_limit_switch(s); return true;
    case CMD_ABOVE: math_fraction(s); return true;
    case CMD_LEFT_RIGHT: math_left_right(s); return true;
    case CMD_MATH_STYLE: {
        Node *n = node_new(&s->nodes, N_STYLE);
        n->subtype = (uint8_t)s->cur_chr;
        tail_append(s, n);
        return true;
    }
    case CMD_MATH_CHOICE: append_choices(s); return true;
    case CMD_NON_SCRIPT: tail_append(s, new_glue_node(s, 0, SUB_COND_MATH_GLUE)); return true;
    case CMD_VCENTER: {
        long spec_code, dimen;
        scan_spec(s, VCENTER_GROUP, &spec_code, &dimen);
        normal_paragraph(s);
        push_nest(s, -VMODE_ID);
        NestFrame *f = CURF(s);
        f->prev_depth = IGNORE_DEPTH;
        f->spec_code = spec_code;
        f->spec_dimen = dimen;
        f->group = VCENTER_GROUP;
        uint32_t t = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYVBOX));
        if (t) begin_token_list(s, toklist_retain(toktab_get(s, t)), TT_EVERY_VBOX);
        return true;
    }
    case CMD_MATH_ACCENT: case CMD_ACCENT: math_ac(s); return true;
    case CMD_RADICAL: math_radical(s); return true;
    case CMD_EQ_NO:
        if (s->mode < 0) { report_illegal_case(s); return true; }
        if (s->cur_group == MATH_SHIFT_GROUP) start_eq_no(s); else off_save(s);
        return true;
    case CMD_MSKIP: append_glue(s); return true;
    case CMD_MKERN: append_kern(s); return true;
    default: return false;
    }
}
