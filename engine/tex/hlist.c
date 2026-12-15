/* Horizontal material: the main loop for characters (TeX's ligature and kern machinery, boundary
 * characters included), spaces, italic correction, accents and discretionaries. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <stdlib.h>
#include <string.h>

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }

long cur_font(TexState *s) { return (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_CURRENT)); }

bool is_char_cmd(int cmd) {
    return cmd == CAT_LETTER || cmd == CAT_OTHER || cmd == CMD_CHAR_GIVEN;
}

static void adjust_space_factor(TexState *s, long chr) {
    long sfc = (long)cell_get(s, CELL(REGION_SFCODE, chr));
    NestFrame *f = CURF(s);
    if (sfc == 1000) f->space_factor = 1000;
    else if (sfc < 1000) { if (sfc > 0) f->space_factor = sfc; }
    else if (f->space_factor < 1000) f->space_factor = 1000;
    else f->space_factor = sfc;
}

/* ---- the main loop (tex.web part 46) ---- */

typedef struct { int c; Node *lp; bool is_char; uint32_t col; } LigItem;    /* col: the column word of the character's token (sync.c, 5.91) */

bool hmode_chars(TexState *s, bool cancel_boundary, uint32_t first_col) {
    NodeVec *L;
    long main_f;
    const Font *F;
    int bchar, false_bchar, cur_l, cur_r;
    size_t cur_q;
    LigItem stack_buf[16], *ls = stack_buf;
    size_t nls = 0, ls_cap = 16;
    bool lft_hit = false, rt_hit = false, ins_disc = false, ligature_present = false;
    long main_k;
    const LigKern *mj = NULL;
    const CharInfo *main_i = NULL;
    bool result;
    uint32_t look_col = SYNC_COL_NONE;
    long prev_class = CHAR_CLASS_MAX;           /* (\XeTeXinterchartoks: the run begins at a boundary) */
    long space_class = 0;
    bool interchar_stop = false;                /* tokens were put before the character that was looked ahead at */

    if (font_is_native(s, cur_font(s))) {
        return native_chars(s, first_col);
    }
#define LS_PUSH(item) do { \
        if (nls == ls_cap) { \
            LigItem *bigger = xmalloc(ls_cap * 2 * sizeof *bigger); \
            memcpy(bigger, ls, nls * sizeof *bigger); \
            if (ls != stack_buf) free(ls); \
            ls = bigger; \
            ls_cap *= 2; \
        } \
        ls[nls++] = (item); \
    } while (0)
#define INFO(c) font_info_of(F, (c))
#define LIST() (&CURF(s)->list)

#define PACK_LIG(rt) do { \
        Node *lig = node_new(&s->nodes, N_LIGATURE); \
        lig->font = (uint16_t)main_f; lig->chr = (uint16_t)cur_l; \
        lig->list = nv_freeze_range(L, cur_q); \
        if (lft_hit) { lig->subtype = 2; lft_hit = false; } \
        if ((rt) && nls == 0) { ++lig->subtype; rt_hit = false; } \
        nv_push(L, lig); ligature_present = false; \
        sync_col_ligature(s, (uint32_t)cur_q); } while (0)

#define WRAPUP(rt) do { \
        if (cur_l < NON_CHAR) { \
            if (L->count > cur_q) { \
                Node *t_ = L->items[L->count - 1]; \
                if (t_->type == N_CHAR && (long)t_->chr == (long)cell_get(s, FONTPAR_CELL(main_f, FP_HYPHEN))) ins_disc = true; \
            } \
            if (ligature_present) PACK_LIG(rt); \
            if (ins_disc) { ins_disc = false; if (s->mode > 0) { Node *d_ = node_new(&s->nodes, N_DISC); nv_push(L, d_); } } \
        } } while (0)

    if (cell_get(s, CELL(REGION_INT, INT_PDFPREPENDKERN)) > 0 || cell_get(s, CELL(REGION_INT, INT_PDFAPPENDKERN)) > 0)
        tex_unsupported(s, "\\pdfprependkern and \\pdfappendkern above zero (the kerns of \\knbccode and \\knaccode between characters: microtype's kerning option)");
    adjust_space_factor(s, s->cur_chr);
    if (xetex_interchar_char(s, &prev_class, &space_class)) {
        return false;                           /* (the tokens are read before the character) */
    }
    main_f = cur_font(s);
    Value nolig_v = cell_get(s, FONTEXP_CELL(main_f, FX_NOLIG));          /* \\pdfnoligatures and \\tagcode, read once */
    F = font_of(s, main_f);
    bchar = F->bchar;
    false_bchar = F->false_bchar;
    if (s->mode > 0 && cur_lang_value(s) != CURF(s)->clang) fix_language(s);
    L = LIST();
    LS_PUSH(((LigItem){(int)s->cur_chr, NULL, true, first_col}));
    cur_l = (int)s->cur_chr;
    cur_q = L->count;
    if (cancel_boundary) main_k = -1;
    else main_k = F->bchar_label;
    if (main_k < 0) goto main_loop_move_2;
    cur_r = cur_l;
    cur_l = NON_CHAR;
    goto main_lig_loop_1;

main_loop_wrapup:
    WRAPUP(rt_hit);
main_loop_move:
    /* If the cursor is immediately followed by the right boundary, goto reswitch */
    if (nls == 0) {
        if (interchar_stop) {
            result = false;                     /* (the tokens are read before the character looked ahead at) */
        } else if (xetex_interchar_post(s, &prev_class, space_class)) {
            result = false;                     /* (the tokens of the boundary are read before the token that ended the run) */
        } else {
            result = true;
        }
        goto done;
    }
    cur_q = L->count;
    cur_l = ls[nls - 1].c;
main_loop_move_1:
    if (!ls[nls - 1].is_char) goto main_loop_move_lig;
main_loop_move_2:
    if (s->cur_chr < F->bc || s->cur_chr > F->ec) {
        char_warning(s, main_f, (int)s->cur_chr);
        --nls;
        result = false;
        goto done;
    }
    main_i = INFO(cur_l);
    if (!main_i || !main_i->exists) {
        char_warning(s, main_f, (int)s->cur_chr);
        --nls;
        result = false;
        goto done;
    }
    nv_push(L, char_node(s, main_f, ls[nls - 1].c));
    sync_col_set(s, (uint32_t)(L->count - 1), ls[nls - 1].col);
    --nls;                                  /* the character node now lives in the list */
main_loop_lookahead:
    /* Look ahead for another character, or leave lig_stack empty if there's none there */
    get_next(s);
    look_col = sync_token_col(s);
    if (s->cur_cmd == CAT_LETTER || s->cur_cmd == CAT_OTHER || s->cur_cmd == CMD_CHAR_GIVEN) goto main_loop_lookahead_1;
    s->draft_fetch = s->draft;
    x_token(s);
    look_col = sync_token_col(s);
    if (s->cur_cmd == CAT_LETTER || s->cur_cmd == CAT_OTHER || s->cur_cmd == CMD_CHAR_GIVEN) goto main_loop_lookahead_1;
    if (s->cur_cmd == CMD_CHAR_NUM) {
        scan_char_num(s);                   /* (the character has the column of \char) */
        s->cur_chr = s->cur_val;
        goto main_loop_lookahead_1;
    }
    if (s->cur_cmd == CMD_NO_BOUNDARY) bchar = NON_CHAR;
    cur_r = bchar;
    nls = 0;
    goto main_lig_loop;
main_loop_lookahead_1:
    adjust_space_factor(s, s->cur_chr);
    if (xetex_interchar_char(s, &prev_class, &space_class)) {
        /* the tokens come before this character: the run ends as at a token that is not a character (XeTeX leaves the run without
         * its right boundary and its ligature, DEVIATIONS.md) */
        interchar_stop = true;
        cur_r = bchar;
        nls = 0;
        goto main_lig_loop;
    }
    LS_PUSH(((LigItem){(int)s->cur_chr, NULL, true, look_col}));
    cur_r = (int)s->cur_chr;
    if (cur_r == false_bchar) cur_r = NON_CHAR;       /* this prevents spurious ligatures */
main_lig_loop:
    /* If there's a ligature/kern command relevant to cur_l and cur_r, adjust the text appropriately */
    if (main_i->tag != LIG_TAG || font_tag_cleared_with(s, main_f, nolig_v, cur_l)) goto main_loop_wrapup;
    if (cur_r == NON_CHAR) goto main_loop_wrapup;
    main_k = main_i->rem;
    mj = &F->lk[main_k];
    if (mj->skip <= 128) goto main_lig_loop_2;
    main_k = 256 * mj->op + mj->rem;
main_lig_loop_1:
    mj = &F->lk[main_k];
main_lig_loop_2:
    if (mj->next == cur_r && mj->skip <= 128) {
        /* Do ligature or kern command, returning to main_lig_loop or main_loop_wrapup or main_loop_move */
        if (mj->op >= 128) {
            WRAPUP(rt_hit);
            nv_push(L, shared_leaf(s, N_KERN, SUB_NORMAL, (int32_t)F->kerns[256 * (mj->op - 128) + mj->rem], 0, 0));
            goto main_loop_move;
        }
        if (cur_l == NON_CHAR) lft_hit = true;
        else if (nls == 0) rt_hit = true;
        switch (mj->op) {
        case 1: case 5:
            cur_l = mj->rem;
            main_i = INFO(cur_l);
            ligature_present = true;
            break;
        case 2: case 6:
            cur_r = mj->rem;
            if (nls == 0) {
                LS_PUSH(((LigItem){cur_r, NULL, false, SYNC_COL_NONE}));
                bchar = NON_CHAR;
            } else if (ls[nls - 1].is_char) {
                Node *mp = char_node(s, main_f, ls[nls - 1].c);
                ls[nls - 1].c = cur_r;
                ls[nls - 1].is_char = false;
                ls[nls - 1].lp = mp;
            } else ls[nls - 1].c = cur_r;
            break;
        case 3:
            cur_r = mj->rem;
            LS_PUSH(((LigItem){cur_r, NULL, false, SYNC_COL_NONE}));
            break;
        case 7: case 11:
            WRAPUP(false);
            cur_q = L->count;
            cur_l = mj->rem;
            main_i = INFO(cur_l);
            ligature_present = true;
            break;
        default:
            cur_l = mj->rem;
            ligature_present = true;
            if (nls == 0) goto main_loop_wrapup;
            goto main_loop_move_1;
        }
        if (mj->op > 4 && mj->op != 7) goto main_loop_wrapup;
        if (cur_l < NON_CHAR) goto main_lig_loop;
        main_k = F->bchar_label;
        goto main_lig_loop_1;
    }
    if (mj->skip == 0) ++main_k;
    else {
        if (mj->skip >= 128) goto main_loop_wrapup;
        main_k += mj->skip + 1;
    }
    goto main_lig_loop_1;

main_loop_move_lig:
    /* Move the cursor past a pseudo-ligature, then goto main_loop_lookahead or main_lig_loop */
    {
        Node *main_p = ls[nls - 1].lp;
        if (main_p) {
            nv_push(L, main_p);
            sync_col_set(s, (uint32_t)(L->count - 1), ls[nls - 1].col);
        }
        --nls;
        main_i = INFO(cur_l);
        ligature_present = true;
        if (nls == 0) {
            if (main_p) goto main_loop_lookahead;
            cur_r = bchar;
        } else cur_r = ls[nls - 1].c;
        goto main_lig_loop;
    }
done:
    for (size_t i = 0; i < nls; ++i) node_release(ls[i].lp);
    if (ls != stack_buf) free(ls);
    return result;
#undef LS_PUSH
#undef INFO
#undef LIST
#undef PACK_LIG
#undef WRAPUP
}

/* TeX's fix_language: a language whatsit when \language no longer agrees with the paragraph's current language */
void fix_language(TexState *s) {
    long l = cur_lang_value(s);
    if (l != CURF(s)->clang) {
        Node *w = node_new(&s->nodes, N_WHATSIT);
        w->subtype = WS_LANGUAGE;
        w->a = (int32_t)l;
        w->width = norm_min((long)cell_get(s, CELL(REGION_INT, INT_LEFTHYPHENMIN)));
        w->height = norm_min((long)cell_get(s, CELL(REGION_INT, INT_RIGHTHYPHENMIN)));
        tail_append(s, w);
        CURF(s)->clang = l;
    }
}

/* ---- spaces ---- */

static GlueSpec font_space_spec(TexState *s) {
    long f = cur_font(s);
    GlueSpec g = {0, 0, 0, 0, 0, 0};
    g.width = (int32_t)cell_get(s, FONTPAR_CELL(f, 2));
    g.stretch = (int32_t)cell_get(s, FONTPAR_CELL(f, 3));
    g.shrink = (int32_t)cell_get(s, FONTPAR_CELL(f, 4));
    return g;
}

static void check_interword_glue(TexState *s) {
    if (cell_get(s, CELL(REGION_INT, INT_PDFADJUSTINTERWORDGLUE)) > 0)
        tex_unsupported(s, "\\pdfadjustinterwordglue above zero (the \\knbscode, \\stbscode and \\shbscode adjustments of interword glue: microtype's spacing option)");
}

void append_normal_space(TexState *s) {
    check_interword_glue(s);
    long space_skip = (long)cell_get(s, CELL(REGION_GLUE, GLUE_SPACESKIP));
    Node *g = NULL;
    if (space_skip == 0) {
        long spec = glue_new(s, font_space_spec(s));
        int32_t a = 0;
        if (spec == 0) {
            a = 1;
        }
        g = shared_leaf(s, N_GLUE, SUB_NORMAL, 0, a, spec);
    } else {
        g = shared_leaf(s, N_GLUE, GLUE_SPACESKIP + 1, 0, 0, space_skip);
    }
    tail_append(s, g);
}

void app_space(TexState *s) {
    check_interword_glue(s);
    long sf = CURF(s)->space_factor;
    long xspace_skip = (long)cell_get(s, CELL(REGION_GLUE, GLUE_XSPACESKIP));
    Node *q;
    if (sf >= 2000 && xspace_skip != 0) q = new_param_glue(s, GLUE_XSPACESKIP);
    else {
        long space_skip = (long)cell_get(s, CELL(REGION_GLUE, GLUE_SPACESKIP));
        GlueSpec g = space_skip != 0 ? glue_get(s, space_skip) : font_space_spec(s);
        if (sf >= 2000) g.width = add32(g.width, (int32_t)cell_get(s, FONTPAR_CELL(cur_font(s), 7)));
        g.stretch = (int32_t)tex_xn_over_d(s, g.stretch, sf, 1000);
        g.shrink = (int32_t)tex_xn_over_d(s, g.shrink, 1000, sf);
        long spec = glue_new(s, g);
        int32_t a = 0;
        if (spec == 0) {
            a = 1;
        }
        q = shared_leaf(s, N_GLUE, SUB_NORMAL, 0, a, spec);
    }
    tail_append(s, q);
}

/* ---- italic correction ---- */

void append_italic_correction(TexState *s) {
    Node *tail = tail_node(s);
    if (!tail) return;
    if (native_has_width(tail)) {
        /* XeTeX: the italic correction of the last glyph */
        Node *kern = new_kern_node(s, native_italic_correction(s, tail), SUB_EXPLICIT);
        tail_append(s, kern);
        return;
    }
    const Node *p;
    if (tail->type == N_CHAR) p = tail;
    else if (tail->type == N_LIGATURE) p = tail;
    else return;
    const Font *f = font_of(s, p->font);
    const CharInfo *ci = font_info_of(f, p->chr);
    tail_append(s, new_kern_node(s, ci ? ci->ic : 0, SUB_EXPLICIT));
}

/* ---- accents ---- */

void do_assignments(TexState *s) {
    for (;;) {
        do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
        if (!is_assignment_cmd(s->cur_cmd)) return;
        s->set_box_allowed = false;
        prefixed_command(s);
        s->set_box_allowed = true;
    }
}

static long font_param(TexState *s, long f, int n) { return (long)cell_get(s, FONTPAR_CELL(f, n)); }

/* Cursor sync (5.91): the accent has the column of the accent command, and the letter its own when it was read from the line, else
 * the accent's (\'e in a macro, or inputenc's). */
void make_accent(TexState *s) {
    uint32_t accent_col = sync_token_col(s);
    scan_char_num(s);
    long f = cur_font(s);
    if (font_is_native(s, f)) {
        tex_unsupported(s, "\\accent in a native font (XeTeX's accents of OpenType fonts)");
    }
    Node *p = new_character(s, f, (int)s->cur_val);
    if (!p) return;
    long x = font_param(s, f, 5);
    double sl = (double)font_param(s, f, 1) / 65536.0;
    long a = font_info_of(font_of(s, f), p->chr)->wd;
    do_assignments(s);
    /* Create a character node q for the next character, but set q:=null if problems arise */
    Node *q = NULL;
    f = cur_font(s);
    uint32_t letter_col = sync_token_col(s);
    if (letter_col == SYNC_COL_NONE || (letter_col & SYNC_COL_INEXACT) != 0) {
        letter_col = accent_col;
    }
    if (font_is_native(s, f) && (s->cur_cmd == CAT_LETTER || s->cur_cmd == CAT_OTHER || s->cur_cmd == CMD_CHAR_GIVEN || s->cur_cmd == CMD_CHAR_NUM)) {
        tex_unsupported(s, "\\accent over a character of a native font (XeTeX's accents of OpenType fonts)");
    }
    if (s->cur_cmd == CAT_LETTER || s->cur_cmd == CAT_OTHER || s->cur_cmd == CMD_CHAR_GIVEN) q = new_character(s, f, (int)s->cur_chr);
    else if (s->cur_cmd == CMD_CHAR_NUM) {
        scan_char_num(s);
        q = new_character(s, f, (int)s->cur_val);
    } else back_input(s);
    NodeVec *L = &CURF(s)->list;
    if (q) {
        /* Append the accent with appropriate kerns, then set p:=q */
        double t = (double)font_param(s, f, 1) / 65536.0;
        const CharInfo *ci = font_info_of(font_of(s, f), q->chr);
        long w = ci->wd, h = ci->ht;
        if (h != x) {
            /* the accent must be shifted up or down */
            NodeVec one = {0};
            nv_push(&one, p);
            Node *box = hpack(s, &one, 0, ADDITIONAL, NULL);
            nv_free(&one);
            box->shift = (int32_t)(x - h);
            p = box;
        }
        long delta = tex_round((double)(w - a) / 2.0 + (double)h * t - (double)x * sl);
        nv_push(L, new_kern_node(s, delta, SUB_ACC_KERN));
        nv_push(L, p);
        if (p->type == N_CHAR) {
            sync_col_set(s, (uint32_t)(L->count - 1), accent_col);
        }
        nv_push(L, new_kern_node(s, -a - delta, SUB_ACC_KERN));
        p = q;
        accent_col = letter_col;
    }
    nv_push(L, p);
    sync_col_set(s, (uint32_t)(L->count - 1), accent_col);
    CURF(s)->space_factor = 1000;
}

/* ---- discretionaries ---- */

void append_discretionary(TexState *s) {
    Node *d = node_new(&s->nodes, N_DISC);
    tail_append(s, d);
    if (s->cur_chr == 1) {
        long c = (long)cell_get(s, FONTPAR_CELL(cur_font(s), FP_HYPHEN));
        long biggest = 255;
        if (font_is_native(s, cur_font(s))) {
            biggest = 0x10FFFF;
        }
        if (c >= 0 && c <= biggest) {
            Node *ch = new_character(s, cur_font(s), (int)c);
            if (ch) d->list = nodelist_from_nodes(&ch, 1);
        }
    } else {
        new_save_level(s, DISC_GROUP);
        scan_left_brace(s);
        push_nest(s, -HMODE_ID);
        NestFrame *f = CURF(s);
        f->space_factor = 1000;
        f->saved_num = 0;
        f->group = DISC_GROUP;
    }
}

void build_discretionary(TexState *s) {
    unsave(s);
    NestFrame *f = CURF(s);
    long stage = f->saved_num;
    NodeVec *L = &f->list;
    /* Prune the current list, if necessary, until it contains only char_node, kern_node, hlist_node,
     * vlist_node, rule_node, and ligature_node items; set n to the length of the list */
    long n = 0;
    for (size_t i = 0; i < L->count; ++i) {
        const Node *p = L->items[i];
        if (p->type != N_CHAR && p->type > N_RULE && p->type != N_KERN && p->type != N_LIGATURE && !native_has_width(p)) {
            print_err(s, "Improper discretionary list");
            error_end(s);
            bool old = begin_diagnostic(s);
            print_nl(s, "The following discretionary sublist has been deleted:");
            NodeVec rest = {0};
            for (size_t k = i; k < L->count; ++k) nv_push(&rest, L->items[k]);
            L = &CURF(s)->list;
            show_box_vec(s, &rest);
            end_diagnostic(s, true, old);
            nv_free(&rest);
            L->count = i;
            break;
        }
        ++n;
    }
    NodeList *list = nv_freeze(&CURF(s)->list);
    pop_nest(s);
    NodeVec *outer = &CURF(s)->list;
    Node *tail = outer->items[outer->count - 1];       /* the discretionary node */
    switch (stage) {
    case 0:
        nodelist_release(tail->list);
        tail->list = list;
        break;
    case 1:
        nodelist_release(tail->list2);
        tail->list2 = list;
        break;
    default:
        /* Attach list p to the current list, and record its length; then finish up and return */
        if (n > 0 && abs(s->mode) == MMODE_ID) {
            print_err(s, "Illegal math ");
            print_esc_lit(s, "discretionary");
            nodelist_release(list);
            n = 0;
            error_end(s);
        } else if (list) {
            nv_append_list(outer, list);
            nodelist_release(list);
        }
        if (n <= 255) tail->subtype = (uint8_t)n;
        else {
            print_err(s, "Discretionary list is too long");
            error_end(s);
        }
        return;
    }
    new_save_level(s, DISC_GROUP);
    scan_left_brace(s);
    push_nest(s, -HMODE_ID);
    f = CURF(s);
    f->space_factor = 1000;
    f->saved_num = stage + 1;
    f->group = DISC_GROUP;
}
