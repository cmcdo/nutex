/* \showbox: TeX's show_box, show_node_list and short_display, in TeX's exact output format. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <math.h>
#include <string.h>

/* Pascal's round, as web2c's zround. */
long tex_round(double r) {
    if (r > 2147483647.0) return 2147483647;
    if (r < -2147483647.0) return -2147483647;
    return r >= 0.0 ? (long)(r + 0.5) : (long)(r - 0.5);
}

static const char *const skip_names[] = {
    "lineskip", "baselineskip", "parskip", "abovedisplayskip", "belowdisplayskip", "abovedisplayshortskip",
    "belowdisplayshortskip", "leftskip", "rightskip", "topskip", "splittopskip", "tabskip", "spaceskip",
    "xspaceskip", "parfillskip", "thinmuskip", "medmuskip", "thickmuskip"};

void print_skip_param(TexState *s, int n) {
    if (n >= 0 && n < (int)(sizeof skip_names / sizeof *skip_names)) print_esc_lit(s, skip_names[n]);
    else print_str(s, "[unknown glue parameter!]");
}

void print_mark_tokens(TexState *s, const TokList *toks) {
    print_char(s, '{');
    show_token_list(s, toks->tokens, toks->length, s->max_print_line - 10);
    print_char(s, '}');
}

static void print_rule_dimen(TexState *s, long d) {
    if (d == NULL_FLAG) print_char(s, '*');
    else print_scaled(s, d);
}

void print_font_and_char(TexState *s, const Node *p) {
    print_font_id(s, p->font);
    print_char(s, ' ');
    print_code(s, p->chr);
}

/* ---- short_display ---- */

static void short_nodes(TexState *s, Node *const *items, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const Node *p = items[i];
        if (p->type == N_CHAR) {
            if (p->font != s->font_in_short_display) {
                print_font_id(s, p->font);
                print_char(s, ' ');
                s->font_in_short_display = p->font;
            }
            print_code(s, p->chr);
            continue;
        }
        if (native_is_word(p)) {
            native_short_display(s, p);
            continue;
        }
        switch (p->type) {
        case N_HLIST: case N_VLIST: case N_INS: case N_WHATSIT: case N_MARK: case N_ADJUST: case N_UNSET:
            print_str(s, "[]");
            break;
        case N_RULE: print_char(s, '|'); break;
        case N_GLUE: if (p->b != 0 || p->a != 0) print_char(s, ' '); break;     /* a zero spec that is not zero_glue itself still counts */
        case N_MATH: print_char(s, '$'); break;
        case N_LIGATURE:
            if (p->list) short_nodes(s, p->list->items, p->list->count);
            break;
        case N_DISC:
            if (p->list) short_nodes(s, p->list->items, p->list->count);
            if (p->list2) short_nodes(s, p->list2->items, p->list2->count);
            /* the replacement text is not shown (TeX 2014 and later) */
            for (int n = p->subtype; n > 0 && i + 1 < count; --n) ++i;
            break;
        default: break;
        }
    }
}

void short_display_nodes(TexState *s, Node *const *items, size_t count) { short_nodes(s, items, count); }

void short_display(TexState *s, const NodeList *l) {
    if (l) short_nodes(s, l->items, l->count);
}

/* ---- show_box ---- */

typedef struct { long depth_threshold, breadth_max; char prefix[1024]; size_t length; } ShowCtx;

static void show_list(TexState *s, ShowCtx *c, Node *const *items, size_t count);

static void sub_list(TexState *s, ShowCtx *c, char mark, const NodeList *l) {
    if (c->length + 1 >= sizeof c->prefix) return;
    c->prefix[c->length++] = mark;
    if (l) show_list(s, c, l->items, l->count);
    else show_list(s, c, NULL, 0);
    --c->length;
}

static void print_write_whatsit(TexState *s, const char *name, const Node *p) {
    print_esc_lit(s, name);
    if (p->a < 16) print_int(s, p->a);
    else if (p->a == 16) print_char(s, '*');
    else print_char(s, '-');
}

static void show_math_node(TexState *s, ShowCtx *c, const Node *p);

static void show_node(TexState *s, ShowCtx *c, const Node *p) {
    switch (p->type) {
    case N_HLIST: case N_VLIST: case N_UNSET:
        print_esc_lit(s, p->type == N_HLIST ? "h" : p->type == N_VLIST ? "v" : "unset");
        print_str(s, "box(");
        print_scaled(s, p->height); print_char(s, '+'); print_scaled(s, p->depth);
        print_str(s, ")x");
        print_scaled(s, p->width);
        if (p->type == N_UNSET) {
            /* the special fields of an unset node: spanned columns, and the stretch and shrink it holds (orders in glue_order
             * and glue_sign, as in TeX) */
            if (p->subtype != 0) { print_str(s, " ("); print_int(s, p->subtype + 1); print_str(s, " columns)"); }
            if (p->a != 0) { print_str(s, ", stretch "); print_glue(s, p->a, p->glue_order, NULL); }
            if (p->b != 0) { print_str(s, ", shrink "); print_glue(s, p->b, p->glue_sign, NULL); }
            sub_list(s, c, '.', p->list);
            break;
        }
        {
            double g = p->glue_set;
            if (g != 0.0 && p->glue_sign != GLUE_NORMAL) {
                print_str(s, ", glue set ");
                if (p->glue_sign == GLUE_SHRINKING) print_str(s, "- ");
                if (fabs(g) > 20000.0) {
                    if (g > 0) print_char(s, '>'); else print_str(s, "< -");
                    print_glue(s, 20000 * UNITY, p->glue_order, NULL);
                } else print_glue(s, tex_round(UNITY * g), p->glue_order, NULL);
            }
        }
        if (p->shift != 0) { print_str(s, ", shifted "); print_scaled(s, p->shift); }
        if (s->etex_mode && p->type == N_HLIST && p->subtype == 2) print_str(s, ", display");     /* e-TeX: box_lr = dlist, never reversed */
        sub_list(s, c, '.', p->list);
        break;
    case N_RULE:
        if (p->subtype == RULE_FORM || p->subtype == RULE_IMAGE) {
            print_esc_lit(s, p->subtype == RULE_FORM ? "pdfrefxform(" : "pdfrefximage(");
            print_rule_dimen(s, p->height); print_char(s, '+'); print_rule_dimen(s, p->depth);
            print_str(s, ")x");
            print_rule_dimen(s, p->width);
            break;
        }
        print_esc_lit(s, "rule(");
        print_rule_dimen(s, p->height); print_char(s, '+'); print_rule_dimen(s, p->depth);
        print_str(s, ")x");
        print_rule_dimen(s, p->width);
        break;
    case N_INS:
        print_esc_lit(s, "insert");
        print_int(s, p->subtype);
        print_str(s, ", natural size ");
        print_scaled(s, p->height);
        print_str(s, "; split(");
        print_spec(s, glue_get(s, p->b), NULL);
        print_char(s, ',');
        print_scaled(s, p->depth);
        print_str(s, "); float cost ");
        print_int(s, p->a);
        sub_list(s, c, '.', p->list);
        break;
    case N_WHATSIT:
        switch (p->subtype) {
        case WS_OPEN:
            print_write_whatsit(s, "openout", p);
            print_char(s, '=');
            print_file_name(s, p->text ? p->text : "");
            break;
        case WS_WRITE:
            print_write_whatsit(s, "write", p);
            print_mark_tokens(s, p->toks);
            break;
        case WS_CLOSE: print_write_whatsit(s, "closeout", p); break;
        case WS_SPECIAL:
            print_esc_lit(s, "special");
            if (p->b) print_str(s, " shipout");
            print_mark_tokens(s, p->toks);
            break;
        case WS_PDF_LITERAL:
            print_esc_lit(s, "pdfliteral");
            if (p->b) print_str(s, " shipout");
            if (p->a == 1) print_str(s, " page"); else if (p->a == 2) print_str(s, " direct");
            print_mark_tokens(s, p->toks);
            break;
        case WS_PDF_COLORSTACK:
            print_esc_lit(s, "pdfcolorstack");
            print_str(s, " ");
            print_int(s, p->a);
            print_str(s, p->b == 0 ? " set" : p->b == 1 ? " push" : p->b == 2 ? " pop" : " current");
            if (p->toks) { print_char(s, ' '); print_mark_tokens(s, p->toks); }      /* pdfTeX prints a space before the braces */
            break;
        case WS_PDF_REFOBJ: {
            print_esc_lit(s, "pdfrefobj");
            size_t n = 0;
            const char *txt = pdf_obj_text(s, p->a, &n);
            if (txt) { print_char(s, '{'); for (size_t i = 0; i < n; ++i) print_code(s, (uint8_t)txt[i]); print_char(s, '}'); }
            break;
        }
        case WS_PDF_ANNOT:
            print_esc_lit(s, "pdfannot");
            print_char(s, '(');
            print_rule_dimen(s, p->height); print_char(s, '+'); print_rule_dimen(s, p->depth);
            print_char(s, ')'); print_char(s, 'x');
            print_rule_dimen(s, p->width);
            print_mark_tokens(s, p->toks);
            break;
        case WS_PDF_STARTLINK: {
            print_esc_lit(s, "pdfstartlink");
            print_char(s, '(');
            print_rule_dimen(s, p->height); print_char(s, '+'); print_rule_dimen(s, p->depth);
            print_char(s, ')'); print_char(s, 'x');
            print_rule_dimen(s, p->width);
            const char *name = p->text, *soh1 = strchr(name, 1), *soh2 = soh1 ? strchr(soh1 + 1, 1) : NULL, *soh3 = soh2 ? strchr(soh2 + 1, 1) : NULL;
            if (soh2 && soh2 > soh1 + 1) {
                print_str(s, " attr{");
                for (const char *q = soh1 + 1; q < soh2; ++q) print_code(s, (uint8_t)*q);
                print_char(s, '}');
            }
            print_str(s, " action ");
            if (soh3) for (const char *q = soh2 + 1; q < soh3; ++q) print_code(s, (uint8_t)*q);
            break;
        }
        case WS_PDF_ENDLINK: print_esc_lit(s, "pdfendlink"); break;
        case WS_PDF_RUNNINGLINK: print_esc_lit(s, p->a ? "pdfrunninglinkon" : "pdfrunninglinkoff"); break;
        case WS_PDF_DEST: {
            static const char *const types[] = {"xyz", "fit", "fith", "fitv", "fitb", "fitbh", "fitbv", "fitr"};
            print_esc_lit(s, "pdfdest");
            if (p->a >= 0) { print_str(s, " num"); print_int(s, p->a); }
            else { print_str(s, " name{"); for (const char *q = p->text; *q; ++q) print_code(s, (uint8_t)*q); print_char(s, '}'); }
            print_char(s, ' ');
            print_str(s, types[p->b & 7]);
            if ((p->b & 7) == 7) {
                print_char(s, '(');
                print_rule_dimen(s, p->height); print_char(s, '+'); print_rule_dimen(s, p->depth);
                print_char(s, ')'); print_char(s, 'x');
                print_rule_dimen(s, p->width);
            }
            if ((p->b & 0x100) && (p->b & 7) == 0) { print_str(s, " zoom"); print_int(s, p->shift); }
            break;
        }
        case WS_PDF_SAVEPOS: print_esc_lit(s, "pdfsavepos"); break;
        case WS_PDF_SAVE: print_esc_lit(s, "pdfsave"); break;
        case WS_PDF_RESTORE: print_esc_lit(s, "pdfrestore"); break;
        case WS_PDF_SETMATRIX:
            print_esc_lit(s, "pdfsetmatrix");
            print_mark_tokens(s, p->toks);
            break;
        case WS_LANGUAGE:
            print_esc_lit(s, "setlanguage");
            print_int(s, p->a);
            print_str(s, " (hyphenmin ");
            print_int(s, p->width);
            print_char(s, ',');
            print_int(s, p->height);
            print_char(s, ')');
            break;
        case WS_NATIVE_WORD:
        case WS_NATIVE_GLYPH:
            native_show(s, p);
            break;
        default: print_str(s, "whatsit?"); break;
        }
        break;
    case N_GLUE:
        if (p->subtype >= SUB_A_LEADERS) {
            print_esc_lit(s, "");
            if (p->subtype == SUB_C_LEADERS) print_char(s, 'c');
            else if (p->subtype == SUB_X_LEADERS) print_char(s, 'x');
            print_str(s, "leaders ");
            print_spec(s, glue_get(s, p->b), NULL);
            if (c->length + 1 < sizeof c->prefix) {
                c->prefix[c->length++] = '.';
                Node *one[1] = {p->leader};
                show_list(s, c, one, 1);
                --c->length;
            }
        } else {
            print_esc_lit(s, "glue");
            if (p->subtype != SUB_NORMAL) {
                print_char(s, '(');
                if (p->subtype < SUB_COND_MATH_GLUE) print_skip_param(s, p->subtype - 1);
                else if (p->subtype == SUB_COND_MATH_GLUE) print_esc_lit(s, "nonscript");
                else print_esc_lit(s, "mskip");
                print_char(s, ')');
            }
            if (p->subtype != SUB_COND_MATH_GLUE) {
                print_char(s, ' ');
                print_spec(s, glue_get(s, p->b), p->subtype < SUB_COND_MATH_GLUE ? NULL : "mu");
            }
        }
        break;
    case N_KERN:
        if (p->subtype != SUB_MU_GLUE) {
            print_esc_lit(s, "kern");
            if (p->subtype != SUB_NORMAL && p->subtype != SUB_MARGIN) print_char(s, ' ');
            print_scaled(s, p->width);
            if (p->subtype == SUB_ACC_KERN) print_str(s, " (for accent)");
            else if (p->subtype == SUB_MARGIN) print_str(s, p->a == 0 ? " (left margin)" : " (right margin)");
        } else {
            print_esc_lit(s, "mkern");
            print_scaled(s, p->width);
            print_str(s, "mu");
        }
        break;
    case N_MATH:
        print_esc_lit(s, "math");
        print_str(s, p->subtype == 0 ? "on" : "off");
        if (p->width != 0) { print_str(s, ", surrounded "); print_scaled(s, p->width); }
        break;
    case N_LIGATURE: {
        Node tmp = *p;
        tmp.type = N_CHAR;
        print_font_and_char(s, &tmp);
        print_str(s, " (ligature ");
        if (p->subtype > 1) print_char(s, '|');
        long saved = s->font_in_short_display;
        s->font_in_short_display = p->font;
        short_display(s, p->list);
        s->font_in_short_display = saved;
        if (p->subtype & 1) print_char(s, '|');
        print_char(s, ')');
        break;
    }
    case N_PENALTY:
        print_esc_lit(s, "penalty ");
        print_int(s, p->a);
        break;
    case N_DISC:
        print_esc_lit(s, "discretionary");
        if (p->subtype > 0) { print_str(s, " replacing "); print_int(s, p->subtype); }
        sub_list(s, c, '.', p->list);
        sub_list(s, c, '|', p->list2);
        break;
    case N_MARK:
        print_esc_lit(s, "mark");
        if (p->a != 0) { print_char(s, 's'); print_int(s, p->a); }
        print_mark_tokens(s, p->toks);
        break;
    case N_ADJUST:
        print_esc_lit(s, "vadjust");
        if (p->subtype) print_str(s, " pre ");
        sub_list(s, c, '.', p->list);
        break;
    default:
        if (p->type >= N_STYLE && p->type <= N_RIGHT) show_math_node(s, c, p);
        else print_str(s, "Unknown node type!");
        break;
    }
}

/* ---- math nodes (tex.web part 34) ---- */

static void print_fam_and_char(TexState *s, const NoadField *f) {
    print_esc_lit(s, "fam");
    print_int(s, f->fam);
    print_char(s, ' ');
    print_code(s, f->chr);
}

static void print_delimiter(TexState *s, const Delim *d) {
    /* XeTeX's: the families and the characters without their planes, overlapping as they may */
    long a = (long)d->sfam * 256 + (long)(d->schr % 0x10000);
    a = a * 0x1000 + (long)d->lfam * 256 + (long)(d->lchr % 0x10000);
    if (a < 0) print_int(s, a); else print_hex(s, a);
}

static void print_style(TexState *s, int c) {
    switch (c / 2) {
    case 0: print_esc_lit(s, "displaystyle"); break;
    case 1: print_esc_lit(s, "textstyle"); break;
    case 2: print_esc_lit(s, "scriptstyle"); break;
    case 3: print_esc_lit(s, "scriptscriptstyle"); break;
    default: print_str(s, "Unknown style!"); break;
    }
}

static void print_subsidiary_data(TexState *s, ShowCtx *c, const NoadField *f, char mark) {
    if ((long)c->length >= c->depth_threshold) {
        if (f->type != MF_EMPTY) print_str(s, " []");
        return;
    }
    if (c->length + 1 >= sizeof c->prefix) return;
    c->prefix[c->length++] = mark;
    switch (f->type) {
    case MF_MATH_CHAR:
        print_ln(s);
        for (size_t k = 0; k < c->length; ++k) print_char(s, (unsigned char)c->prefix[k]);
        print_fam_and_char(s, f);
        break;
    case MF_SUB_BOX: {
        Node *one[1] = {f->box};
        show_list(s, c, one, f->box ? 1 : 0);
        break;
    }
    case MF_SUB_MLIST:
        if (!f->list) {
            print_ln(s);
            for (size_t k = 0; k < c->length; ++k) print_char(s, (unsigned char)c->prefix[k]);
            print_str(s, "{}");
        } else show_list(s, c, f->list->items, f->list->count);
        break;
    default: break;
    }
    --c->length;
}

static void show_math_node(TexState *s, ShowCtx *c, const Node *p) {
    const Noad *d = p->noad;
    switch (p->type) {
    case N_STYLE: print_style(s, p->subtype); return;
    case N_CHOICE:
        print_esc_lit(s, "mathchoice");
        sub_list(s, c, 'D', d->choice[0]);
        sub_list(s, c, 'T', d->choice[1]);
        sub_list(s, c, 'S', d->choice[2]);
        sub_list(s, c, 's', d->choice[3]);
        return;
    case N_FRACTION:
        print_esc_lit(s, "fraction, thickness ");
        if (d->thickness == DEFAULT_CODE) print_str(s, "= default"); else print_scaled(s, d->thickness);
        if (d->ldel.sfam || d->ldel.schr || d->ldel.lfam || d->ldel.lchr) { print_str(s, ", left-delimiter "); print_delimiter(s, &d->ldel); }
        if (d->rdel.sfam || d->rdel.schr || d->rdel.lfam || d->rdel.lchr) { print_str(s, ", right-delimiter "); print_delimiter(s, &d->rdel); }
        print_subsidiary_data(s, c, &d->supscr, '\\');
        print_subsidiary_data(s, c, &d->subscr, '/');
        return;
    default: break;
    }
    switch (p->type) {
    case N_ORD: print_esc_lit(s, "mathord"); break;
    case N_OP: print_esc_lit(s, "mathop"); break;
    case N_BIN: print_esc_lit(s, "mathbin"); break;
    case N_REL: print_esc_lit(s, "mathrel"); break;
    case N_OPEN: print_esc_lit(s, "mathopen"); break;
    case N_CLOSE: print_esc_lit(s, "mathclose"); break;
    case N_PUNCT: print_esc_lit(s, "mathpunct"); break;
    case N_INNER: print_esc_lit(s, "mathinner"); break;
    case N_OVER: print_esc_lit(s, "overline"); break;
    case N_UNDER: print_esc_lit(s, "underline"); break;
    case N_VCENTER: print_esc_lit(s, "vcenter"); break;
    case N_RADICAL: print_esc_lit(s, "radical"); print_delimiter(s, &d->ldel); break;
    case N_ACCENT: print_esc_lit(s, "accent"); print_fam_and_char(s, &d->accent); break;
    case N_LEFT: print_esc_lit(s, "left"); print_delimiter(s, &d->ldel); break;
    case N_RIGHT:
        print_esc_lit(s, p->subtype == SUB_NORMAL ? "right" : "middle");
        print_delimiter(s, &d->ldel);
        break;
    default: break;
    }
    if (p->type < N_LEFT) {
        if (p->subtype != SUB_NORMAL) print_esc_lit(s, p->subtype == LIMITS_ON ? "limits" : "nolimits");
        print_subsidiary_data(s, c, &d->nucleus, '.');
    }
    print_subsidiary_data(s, c, &d->supscr, '^');
    print_subsidiary_data(s, c, &d->subscr, '_');
}

static void show_list(TexState *s, ShowCtx *c, Node *const *items, size_t count) {
    if ((long)c->length > c->depth_threshold) {
        if (count > 0) print_str(s, " []");
        return;
    }
    long n = 0;
    for (size_t i = 0; i < count; ++i) {
        print_ln(s);
        for (size_t k = 0; k < c->length; ++k) print_char(s, (unsigned char)c->prefix[k]);
        if (++n > c->breadth_max) { print_str(s, "etc."); return; }
        const Node *p = items[i];
        if (p->type == N_CHAR) print_font_and_char(s, p);
        else show_node(s, c, p);
    }
}

/* show_box(p) of a list; `depth` and `breadth` override the parameters (the tracing of
 * assignments shows a box register with depth 0 and breadth 1). */
void show_box_list(TexState *s, const NodeList *l, long depth, long breadth) {
    ShowCtx c = {depth, breadth, {0}, 0};
    if (c.breadth_max <= 0) c.breadth_max = 5;
    if (l) show_list(s, &c, l->items, l->count);
    print_ln(s);
}

void show_box_node(TexState *s, Node *node) {
    long depth = (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXDEPTH));
    long breadth = (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXBREADTH));
    ShowCtx c = {depth, breadth, {0}, 0};
    if (c.breadth_max <= 0) c.breadth_max = 5;
    Node *one[1] = {node};
    show_list(s, &c, one, 1);
    print_ln(s);
}

void show_box_vec(TexState *s, const NodeVec *v) {
    long depth = (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXDEPTH));
    long breadth = (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXBREADTH));
    ShowCtx c = {depth, breadth, {0}, 0};
    if (c.breadth_max <= 0) c.breadth_max = 5;
    show_list(s, &c, v->items, v->count);
    print_ln(s);
}

/* A box register's contents shown the way \tracingassigns does: depth 0, breadth 1. */
void show_box_brief(TexState *s, Node *node) {
    ShowCtx c = {0, 1, {0}, 0};
    Node *one[1] = {node};
    show_list(s, &c, one, 1);
}
