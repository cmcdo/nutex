/* e-TeX expressions: \numexpr, \dimexpr, \glueexpr, \muexpr (documented algorithm, TeX's
 * integer arithmetic throughout). */
#include "tex.h"

#include <stdlib.h>
#include <string.h>

enum { EXPR_NONE, EXPR_ADD, EXPR_SUB, EXPR_MULT, EXPR_DIV, EXPR_SCALE };

/* An integer or dimension in n, a glue in g; fresh: g is a spec of its own, where e-TeX's would be a new one rather than the operand's
 * (an expression that is one glue operand, in parentheses or not, hands on that operand's spec; any operator copies it). */
typedef struct { long n; GlueSpec g; bool fresh; } Val;

typedef struct {
    int l, s, r;
    Val e, t;
    long n;
} Frame;

static long add_or_sub(TexState *s, long x, long y, long max_answer, bool negative) {
    long a = 0;
    if (negative) y = -y;
    if (x >= 0) { if (y <= max_answer - x) a = x + y; else s->arith_error = true; }
    else if (y >= -max_answer - x) a = x + y;
    else s->arith_error = true;
    return a;
}

static long quotient(TexState *s, long n, long d) {
    bool negative = false;
    if (d == 0) { s->arith_error = true; return 0; }
    if (d < 0) { d = -d; negative = true; }
    if (n < 0) { n = -n; negative = !negative; }
    long a = n / d;
    n = n - a * d;
    d = n - d;
    if (d + n >= 0) ++a;
    return negative ? -a : a;
}

long tex_fract(TexState *s, long x, long n, long d, long max_answer) {
    bool negative;
    long a = 0, f, h, r, t;
    if (d == 0) goto too_big;
    if (d > 0) negative = false; else { d = -d; negative = true; }
    if (x < 0) { x = -x; negative = !negative; }
    else if (x == 0) return 0;
    if (n < 0) { n = -n; negative = !negative; }
    t = n / d;
    if (t > max_answer / x) goto too_big;
    a = t * x;
    n = n - t * d;
    if (n == 0) goto found;
    t = x / d;
    if (t > (max_answer - a) / n) goto too_big;
    a = a + t * n;
    x = x - t * d;
    if (x == 0) goto found;
    if (x < n) { t = x; x = n; n = t; }
    f = 0;
    r = (d / 2) - d;
    h = -r;
    for (;;) {
        if (n & 1) {
            r += x;
            if (r >= 0) { r -= d; ++f; }
        }
        n /= 2;
        if (n == 0) break;
        if (x < h) x += x;
        else {
            t = x - d;
            x = t + x;
            f += n;
            if (x < n) {
                if (x == 0) break;
                t = x; x = n; n = t;
            }
        }
    }
    if (f > max_answer - a) goto too_big;
    a += f;
found:
    return negative ? -a : a;
too_big:
    s->arith_error = true;
    return 0;
}

static void normalize(GlueSpec *g) {
    if (g->stretch == 0) g->stretch_order = 0;
    if (g->shrink == 0) g->shrink_order = 0;
}

void scan_expr(TexState *s, int code) {
    (void)code;
    int l = s->cur_val_level;
    bool a = s->arith_error, b = false;
    StrBuf *frames = sb_new(s);       /* pooled, so an overflow error cannot leak it */
    size_t depth = 0, capacity = 0;
    int r, st, o;
    Val e, t, f;
    long n;
    e.n = t.n = f.n = 0; e.g = t.g = f.g = glue_zero();
    e.fresh = false;
    t.fresh = false;
    f.fresh = false;
    /* while a comparison's operands are scanned: an expression of one term, with no parentheses, has the term's source */
    CmpSrc term_src;
    memset(&term_src, 0, sizeof term_src);
    term_src.kind = CMP_SRC_NONE;
    int nterms = 0;
    bool parens = false;

restart:
    r = EXPR_NONE; e.n = 0; e.g = glue_zero(); st = EXPR_NONE; t.n = 0; t.g = glue_zero(); n = 0;
    e.fresh = false;
    t.fresh = false;
cont:
    o = st == EXPR_NONE ? l : INT_VAL;
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER);
    if (s->cur_tok == TOK_CHAR(CAT_OTHER, '(')) {
        if (depth == capacity) {
            capacity = capacity ? capacity * 2 : 8;
            frames->data = xrealloc(frames->data, capacity * sizeof(Frame));
            frames->capacity = capacity * sizeof(Frame);
        }
        Frame *q = &((Frame *)frames->data)[depth++];
        q->l = l; q->s = st; q->r = r; q->e = e; q->t = t; q->n = n;
        l = o;
        parens = true;
        goto restart;
    }
    back_input(s);
    if (o == INT_VAL) scan_int(s);
    else if (o == DIMEN_VAL) scan_normal_dimen(s);
    else if (o == GLUE_VAL) scan_normal_glue(s);
    else scan_mu_glue(s);
    nterms += 1;
    if (s->cmp.on && (o == INT_VAL || o == DIMEN_VAL)) {
        term_src = s->cmp.src;
    }
    if (o >= GLUE_VAL) {
        f.g = glue_get(s, s->cur_val);
        f.n = 0;
        f.fresh = s->glue_fresh;
    } else {
        f.n = s->cur_val;
        f.g = glue_zero();
        f.fresh = false;
    }
found:
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER);
    if (s->cur_tok == TOK_CHAR(CAT_OTHER, '+')) o = EXPR_ADD;
    else if (s->cur_tok == TOK_CHAR(CAT_OTHER, '-')) o = EXPR_SUB;
    else if (s->cur_tok == TOK_CHAR(CAT_OTHER, '*')) o = EXPR_MULT;
    else if (s->cur_tok == TOK_CHAR(CAT_OTHER, '/')) o = EXPR_DIV;
    else {
        o = EXPR_NONE;
        if (depth == 0) {
            if (s->cur_cmd != CMD_RELAX) back_input(s);
        } else if (s->cur_tok != TOK_CHAR(CAT_OTHER, ')')) {
            print_err(s, "Missing ) inserted for expression");
            back_error_end(s);
        }
    }
    s->arith_error = b;
    /* Make sure that f is in the proper range */
    if (l == INT_VAL || st > EXPR_SUB) {
        if (f.n > INFINITY_INT || f.n < -INFINITY_INT) { s->arith_error = true; f.n = 0; }
    } else if (l == DIMEN_VAL) {
        if (labs(f.n) > MAX_DIMEN) { s->arith_error = true; f.n = 0; }
    } else {
        if (labs(f.g.width) > MAX_DIMEN || labs(f.g.stretch) > MAX_DIMEN || labs(f.g.shrink) > MAX_DIMEN) {
            s->arith_error = true;
            f.g = glue_zero();
            f.fresh = true;                     /* (new_spec(zero_glue)) */
        }
    }
    switch (st) {
    case EXPR_NONE:
        if (l >= GLUE_VAL && o != EXPR_NONE) {
            t.g = f.g;
            normalize(&t.g);
            t.fresh = true;                     /* (new_spec(f): the term is changed in place) */
        } else {
            t.n = f.n;
            t.g = f.g;
            t.fresh = f.fresh;
        }
        break;
    case EXPR_MULT:
        if (o == EXPR_DIV) { n = f.n; o = EXPR_SCALE; }
        else if (l == INT_VAL) t.n = mult_and_add(s, t.n, f.n, 0, 017777777777L);
        else if (l == DIMEN_VAL) t.n = nx_plus_y(s, t.n, f.n, 0);
        else {
            t.g.width = (int32_t)nx_plus_y(s, t.g.width, f.n, 0);
            t.g.stretch = (int32_t)nx_plus_y(s, t.g.stretch, f.n, 0);
            t.g.shrink = (int32_t)nx_plus_y(s, t.g.shrink, f.n, 0);
        }
        break;
    case EXPR_DIV:
        if (l < GLUE_VAL) t.n = quotient(s, t.n, f.n);
        else {
            t.g.width = (int32_t)quotient(s, t.g.width, f.n);
            t.g.stretch = (int32_t)quotient(s, t.g.stretch, f.n);
            t.g.shrink = (int32_t)quotient(s, t.g.shrink, f.n);
        }
        break;
    case EXPR_SCALE:
        if (l == INT_VAL) t.n = tex_fract(s, t.n, n, f.n, INFINITY_INT);
        else if (l == DIMEN_VAL) t.n = tex_fract(s, t.n, n, f.n, MAX_DIMEN);
        else {
            t.g.width = (int32_t)tex_fract(s, t.g.width, n, f.n, MAX_DIMEN);
            t.g.stretch = (int32_t)tex_fract(s, t.g.stretch, n, f.n, MAX_DIMEN);
            t.g.shrink = (int32_t)tex_fract(s, t.g.shrink, n, f.n, MAX_DIMEN);
        }
        break;
    default: break;
    }
    if (o > EXPR_SUB) st = o;
    else {
        st = EXPR_NONE;
        if (r == EXPR_NONE) {
            e.n = t.n;
            e.g = t.g;
            e.fresh = t.fresh;
        }
        else if (l == INT_VAL) e.n = add_or_sub(s, e.n, t.n, INFINITY_INT, r == EXPR_SUB);
        else if (l == DIMEN_VAL) e.n = add_or_sub(s, e.n, t.n, MAX_DIMEN, r == EXPR_SUB);
        else {
            bool neg = r == EXPR_SUB;
            e.g.width = (int32_t)add_or_sub(s, e.g.width, t.g.width, MAX_DIMEN, neg);
            if (e.g.stretch_order == t.g.stretch_order) e.g.stretch = (int32_t)add_or_sub(s, e.g.stretch, t.g.stretch, MAX_DIMEN, neg);
            else if (e.g.stretch_order < t.g.stretch_order && t.g.stretch != 0) { e.g.stretch = t.g.stretch; e.g.stretch_order = t.g.stretch_order; }
            if (e.g.shrink_order == t.g.shrink_order) e.g.shrink = (int32_t)add_or_sub(s, e.g.shrink, t.g.shrink, MAX_DIMEN, neg);
            else if (e.g.shrink_order < t.g.shrink_order && t.g.shrink != 0) { e.g.shrink = t.g.shrink; e.g.shrink_order = t.g.shrink_order; }
            normalize(&e.g);
        }
        r = o;
    }
    b = s->arith_error;
    if (o != EXPR_NONE) goto cont;
    if (depth > 0) {
        f = e;
        Frame *q = &((Frame *)frames->data)[--depth];
        e = q->e; t = q->t; n = q->n; st = q->s; r = q->r; l = q->l;
        goto found;
    }
    sb_free(s, frames);
    if (b) {
        print_err(s, "Arithmetic overflow");
        error_end(s);
        if (l >= GLUE_VAL) {
            e.g = glue_zero();
            e.fresh = false;                    /* (zero_glue itself) */
        } else {
            e.n = 0;
        }
    }
    s->arith_error = a;
    if (l >= GLUE_VAL) {
        s->cur_val = glue_new(s, e.g);
        s->internal_glue_fresh = e.fresh;
    } else {
        s->cur_val = e.n;
    }
    s->cur_val_level = l;
    if (s->cmp.on) {
        if (nterms != 1 || parens || b || (l != INT_VAL && l != DIMEN_VAL)) {
            term_src.kind = CMP_SRC_NONE;
        }
        s->cmp.src = term_src;
    }
}
