/* POSIX extended regular expressions with the GNU C library's results (posixre.h), for \pdfmatch.
 *
 * The pattern is read as the GNU library's regcomp reads it with REG_EXTENDED in the C locale (regcomp.c: peek_token, parse_reg_exp,
 * parse_branch, parse_expression, parse_sub_exp, parse_dup_op, parse_bracket_exp), into a tree of the same shape: x{m,n} becomes m
 * copies of x followed by nested optional copies, x+ becomes x x*, and the subexpressions become pairs of open and close nodes. The
 * nodes of the tree are numbered in the library's order (after its tree, children first), and every node that does not consume a
 * character (an alternation, a repetition, an open or close, an anchor) goes on to its one or two successors, the lower numbered
 * first. With REG_ICASE the library makes the pattern and the string upper case (C locale: A-Z only) before it reads them, except
 * the character after a backslash and the names of character classes, which keep their case.
 *
 * regexec finds the leftmost start that has a match, and the longest match from there (a simulation of the automaton that keeps, for
 * every node, the leftmost start that reaches it). For the subexpressions the library then walks the automaton from the start to the
 * end of that match, at each choice taking the first successor from which the end can still be reached (regexec.c: sift_states_
 * backward, set_regs, proceed_next_node, update_regs); this file walks it the same way, with the same rules for subexpressions that
 * match empty inside a repetition and for loops of nodes that consume nothing.
 *
 * Back references are read (and their errors reported) but not matched: posixre_compile says so, and \pdfmatch stops with an error
 * that names them. */
#include "posixre.h"

#include "xalloc.h"

#include <stdint.h>
#include <string.h>

/* ---- the pattern's tokens (regcomp.c, peek_token and peek_token_bracket) ---- */

typedef enum {
    TK_CHAR, TK_ALT, TK_STAR, TK_PLUS, TK_QUESTION, TK_OPEN_DUP, TK_CLOSE_DUP, TK_OPEN_SUB, TK_CLOSE_SUB, TK_OPEN_BRACKET,
    TK_PERIOD, TK_ANCHOR, TK_BACKREF, TK_WORD, TK_NOTWORD, TK_SPACE, TK_NOTSPACE, TK_BACKSLASH, TK_END
} TokenType;

typedef enum {
    BT_CHAR, BT_OPEN_COLL, BT_OPEN_EQUIV, BT_OPEN_CLASS, BT_RANGE, BT_CLOSE, BT_NON_MATCH, BT_END
} BracketType;

/* the contexts of anchors: ^ $ \` \' \< \> \b \B, and the two halves \b and \B are made of */
typedef enum {
    CTX_LINE_FIRST, CTX_LINE_LAST, CTX_BUF_FIRST, CTX_BUF_LAST, CTX_WORD_FIRST, CTX_WORD_LAST, CTX_WORD_DELIM,
    CTX_NOT_WORD_DELIM, CTX_INSIDE_WORD, CTX_INSIDE_NOTWORD
} Context;

typedef struct {
    TokenType type;
    unsigned char c;            /* the character (for every token: the byte it was read from) */
    Context ctx;                /* TK_ANCHOR */
    int index;                  /* TK_BACKREF: the subexpression, from 0 */
} Token;

typedef struct {
    BracketType type;
    unsigned char c;
} BracketToken;

/* ---- the tree (regcomp.c's bin_tree_t) ---- */

typedef enum {
    TR_CHAR, TR_SET, TR_PERIOD, TR_ANCHOR, TR_BACKREF, TR_CONCAT, TR_ALT, TR_STAR, TR_SUBEXP, TR_OPEN, TR_CLOSE, TR_END
} TreeType;

typedef struct {
    TreeType type;
    int left, right, parent;    /* -1 for none */
    unsigned char c;            /* TR_CHAR */
    int set;                    /* TR_SET: the index of its set */
    Context ctx;                /* TR_ANCHOR */
    int group;                  /* TR_SUBEXP, TR_OPEN, TR_CLOSE, TR_BACKREF: the subexpression, from 0 */
    bool opt;                   /* the library's opt_subexp: a subexpression repeated by * ? or {0,n} */
    int first;                  /* the tree node the automaton enters this subtree by */
    int next;                   /* the tree node that follows this subtree (-1 after the end) */
    int node;                   /* the automaton's node (for a concatenation, its first's) */
} Tree;

typedef uint8_t ByteSet[32];

/* What the library's error codes say (regerror) */
static const char MSG_BADPAT[] = "Invalid regular expression";
static const char MSG_ECOLLATE[] = "Invalid collation character";
static const char MSG_ECTYPE[] = "Invalid character class name";
static const char MSG_EESCAPE[] = "Trailing backslash";
static const char MSG_ESUBREG[] = "Invalid back reference";
static const char MSG_EBRACK[] = "Unmatched [, [^, [:, [., or [=";
static const char MSG_EPAREN[] = "Unmatched ( or \\(";
static const char MSG_EBRACE[] = "Unmatched \\{";
static const char MSG_BADBR[] = "Invalid content of \\{\\}";
static const char MSG_ERANGE[] = "Invalid range end";
static const char MSG_BADRPT[] = "Invalid preceding regular expression";
static const char MSG_ESIZE[] = "Regular expression too big";

enum { DUP_MAX = 0x7fff, BRACKET_NAME_MAX = 32 };

typedef struct {
    const unsigned char *raw;   /* the pattern as given */
    unsigned char *up;          /* the pattern as the library reads it: upper case with REG_ICASE */
    size_t length;
    size_t pos;
    bool icase;
    Tree *tree;
    size_t ntree, tree_cap;
    ByteSet *sets;
    size_t nsets, set_cap;
    size_t nsub;
    uint32_t completed;         /* the library's completed_bkref_map: the subexpressions 1 to 9 that have been closed */
    bool backref;
    int nest;
    const char *err;            /* the first error: everything stops there */
    bool too_big;
    /* the passes from the tree to the automaton */
    int *subexp_map;
    size_t nnodes;
    struct Node *nfa;
} Parser;

static bool is_upper_ascii(unsigned char c) {
    return c >= 'A' && c <= 'Z';
}

static bool is_lower_ascii(unsigned char c) {
    return c >= 'a' && c <= 'z';
}

static bool is_digit_ascii(unsigned char c) {
    return c >= '0' && c <= '9';
}

static bool is_alnum_ascii(unsigned char c) {
    return is_upper_ascii(c) || is_lower_ascii(c) || is_digit_ascii(c);
}

static unsigned char upper_ascii(unsigned char c) {
    if (is_lower_ascii(c)) {
        return (unsigned char)(c - 'a' + 'A');
    }
    return c;
}

/* The library's word characters in the C locale (init_word_char) */
static bool is_word_char(unsigned char c) {
    return is_alnum_ascii(c) || c == '_';
}

static void fail(Parser *p, const char *message) {
    if (p->err == NULL) {
        p->err = message;
    }
}

static int tree_new(Parser *p, TreeType type, int left, int right) {
    if (p->ntree >= POSIXRE_MAX_NODES) {
        p->too_big = true;
        fail(p, MSG_ESIZE);
        return -1;
    }
    p->tree = xgrow(p->tree, &p->tree_cap, p->ntree + 1, sizeof *p->tree, 64);
    int t = (int)p->ntree;
    p->ntree += 1;
    Tree *n = &p->tree[t];
    memset(n, 0, sizeof *n);
    n->type = type;
    n->left = left;
    n->right = right;
    n->parent = -1;
    n->first = -1;
    n->next = -1;
    n->node = -1;
    if (left >= 0) {
        p->tree[left].parent = t;
    }
    if (right >= 0) {
        p->tree[right].parent = t;
    }
    return t;
}

static int set_new(Parser *p, const ByteSet set) {
    p->sets = xgrow(p->sets, &p->set_cap, p->nsets + 1, sizeof *p->sets, 8);
    memcpy(p->sets[p->nsets], set, sizeof(ByteSet));
    int index = (int)p->nsets;
    p->nsets += 1;
    return index;
}

static void set_add(ByteSet set, unsigned char c) {
    set[c >> 3] = (uint8_t)(set[c >> 3] | (1u << (c & 7)));
}

static bool set_has(const ByteSet set, unsigned char c) {
    return ((set[c >> 3] >> (c & 7)) & 1u) != 0;
}

/* A copy of subtree t (the library's duplicate_tree): every node copied, the copy without a parent, and none of its
 * subexpressions marked optional. */
static int tree_copy(Parser *p, int t) {
    /* an explicit stack of (original, parent of the copy, which side) instead of recursion: copies nest as deep as their trees */
    size_t cap = 0;
    size_t depth = 0;
    int *stack = NULL;
    int root = -1;
    stack = xgrow(stack, &cap, 3, sizeof *stack, 48);
    stack[0] = t;
    stack[1] = -1;
    stack[2] = 0;
    depth = 3;
    while (depth > 0) {
        depth -= 3;
        int original = stack[depth];
        int parent = stack[depth + 1];
        int side = stack[depth + 2];
        int copy = tree_new(p, p->tree[original].type, -1, -1);
        if (copy < 0) {
            free(stack);
            return -1;
        }
        Tree *from = &p->tree[original];
        Tree *to = &p->tree[copy];
        to->c = from->c;
        to->set = from->set;
        to->ctx = from->ctx;
        to->group = from->group;
        to->opt = false;                        /* (create_token_tree: a copy is not marked optional, nor what it holds) */
        to->parent = parent;
        if (parent < 0) {
            root = copy;
        } else if (side == 0) {
            p->tree[parent].left = copy;
        } else {
            p->tree[parent].right = copy;
        }
        int left = from->left;
        int right = from->right;
        stack = xgrow(stack, &cap, depth + 6, sizeof *stack, 48);
        if (right >= 0) {
            stack[depth] = right;
            stack[depth + 1] = copy;
            stack[depth + 2] = 1;
            depth += 3;
        }
        if (left >= 0) {
            stack[depth] = left;
            stack[depth + 1] = copy;
            stack[depth + 2] = 0;
            depth += 3;
        }
    }
    free(stack);
    return root;
}

/* peek_token for RE_SYNTAX_POSIX_EXTENDED without REG_NEWLINE: the token at the current position, and its length in bytes. */
static size_t peek_token(const Parser *p, Token *tok) {
    memset(tok, 0, sizeof *tok);
    if (p->pos >= p->length) {
        tok->type = TK_END;
        return 0;
    }
    unsigned char c = p->up[p->pos];
    tok->c = c;
    tok->type = TK_CHAR;
    if (c == '\\') {
        if (p->pos + 1 >= p->length) {
            tok->type = TK_BACKSLASH;
            return 1;
        }
        unsigned char c2 = p->raw[p->pos + 1];          /* (re_string_peek_byte_case: the character keeps its case) */
        tok->c = c2;
        tok->type = TK_CHAR;
        if (c2 >= '1' && c2 <= '9') {
            tok->type = TK_BACKREF;
            tok->index = c2 - '1';
        } else if (c2 == '<') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_WORD_FIRST;
        } else if (c2 == '>') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_WORD_LAST;
        } else if (c2 == 'b') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_WORD_DELIM;
        } else if (c2 == 'B') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_NOT_WORD_DELIM;
        } else if (c2 == 'w') {
            tok->type = TK_WORD;
        } else if (c2 == 'W') {
            tok->type = TK_NOTWORD;
        } else if (c2 == 's') {
            tok->type = TK_SPACE;
        } else if (c2 == 'S') {
            tok->type = TK_NOTSPACE;
        } else if (c2 == '`') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_BUF_FIRST;
        } else if (c2 == '\'') {
            tok->type = TK_ANCHOR;
            tok->ctx = CTX_BUF_LAST;
        }
        return 2;
    }
    switch (c) {
    case '|':
        tok->type = TK_ALT;
        break;
    case '*':
        tok->type = TK_STAR;
        break;
    case '+':
        tok->type = TK_PLUS;
        break;
    case '?':
        tok->type = TK_QUESTION;
        break;
    case '{':
        tok->type = TK_OPEN_DUP;
        break;
    case '}':
        tok->type = TK_CLOSE_DUP;
        break;
    case '(':
        tok->type = TK_OPEN_SUB;
        break;
    case ')':
        tok->type = TK_CLOSE_SUB;
        break;
    case '[':
        tok->type = TK_OPEN_BRACKET;
        break;
    case '.':
        tok->type = TK_PERIOD;
        break;
    case '^':
        tok->type = TK_ANCHOR;
        tok->ctx = CTX_LINE_FIRST;
        break;
    case '$':
        tok->type = TK_ANCHOR;
        tok->ctx = CTX_LINE_LAST;
        break;
    default:
        break;
    }
    return 1;
}

static void fetch_token(Parser *p, Token *tok) {
    size_t length = peek_token(p, tok);
    p->pos += length;
}

/* peek_token_bracket: backslashes are ordinary in a bracket expression */
static size_t peek_bracket(const Parser *p, BracketToken *tok) {
    if (p->pos >= p->length) {
        tok->type = BT_END;
        tok->c = 0;
        return 0;
    }
    unsigned char c = p->up[p->pos];
    tok->c = c;
    if (c == '[') {
        unsigned char c2 = 0;
        if (p->pos + 1 < p->length) {
            c2 = p->up[p->pos + 1];
        }
        tok->c = c2;
        if (c2 == '.') {
            tok->type = BT_OPEN_COLL;
            return 2;
        }
        if (c2 == '=') {
            tok->type = BT_OPEN_EQUIV;
            return 2;
        }
        if (c2 == ':') {
            tok->type = BT_OPEN_CLASS;
            return 2;
        }
        tok->type = BT_CHAR;
        tok->c = c;
        return 1;
    }
    if (c == '-') {
        tok->type = BT_RANGE;
    } else if (c == ']') {
        tok->type = BT_CLOSE;
    } else if (c == '^') {
        tok->type = BT_NON_MATCH;
    } else {
        tok->type = BT_CHAR;
    }
    return 1;
}

typedef enum { EL_CHAR, EL_COLL, EL_EQUIV, EL_CLASS } ElementType;

typedef struct {
    ElementType type;
    unsigned char c;                        /* EL_CHAR */
    char name[BRACKET_NAME_MAX + 1];        /* the others */
} Element;

/* parse_bracket_symbol: the name of [.x.], [=x=] or [:name:], after its opening */
static void parse_bracket_symbol(Parser *p, Element *elem, const BracketToken *tok) {
    unsigned char delim = tok->c;
    if (p->pos >= p->length) {
        fail(p, MSG_EBRACK);
        return;
    }
    size_t i = 0;
    for (;;) {
        if (i >= BRACKET_NAME_MAX) {
            fail(p, MSG_EBRACK);
            return;
        }
        unsigned char ch = 0;
        if (tok->type == BT_OPEN_CLASS) {
            ch = p->raw[p->pos];                    /* (re_string_fetch_byte_case) */
        } else {
            ch = p->up[p->pos];
        }
        p->pos += 1;
        if (p->pos >= p->length) {
            fail(p, MSG_EBRACK);
            return;
        }
        if (ch == delim && p->up[p->pos] == ']') {
            break;
        }
        elem->name[i] = (char)ch;
        i += 1;
    }
    p->pos += 1;
    elem->name[i] = 0;
    switch (tok->type) {
    case BT_OPEN_COLL:
        elem->type = EL_COLL;
        break;
    case BT_OPEN_EQUIV:
        elem->type = EL_EQUIV;
        break;
    case BT_OPEN_CLASS:
        elem->type = EL_CLASS;
        break;
    case BT_CHAR:
    case BT_RANGE:
    case BT_CLOSE:
    case BT_NON_MATCH:
    case BT_END:
        break;
    }
}

/* parse_bracket_element: one character or one [. .] [= =] [: :] of a bracket expression; a '-' that is not first is only allowed
 * just before the closing bracket */
static void parse_bracket_element(Parser *p, Element *elem, const BracketToken *tok, size_t length, bool accept_hyphen) {
    p->pos += length;
    if (tok->type == BT_OPEN_COLL || tok->type == BT_OPEN_CLASS || tok->type == BT_OPEN_EQUIV) {
        parse_bracket_symbol(p, elem, tok);
        return;
    }
    if (tok->type == BT_RANGE && !accept_hyphen) {
        BracketToken after;
        (void)peek_bracket(p, &after);
        if (after.type != BT_CLOSE) {
            fail(p, MSG_ERANGE);
            return;
        }
    }
    elem->type = EL_CHAR;
    elem->c = tok->c;
}

/* The character classes of the C locale */
static bool class_has(const char *name, unsigned char c) {
    if (strcmp(name, "alpha") == 0) {
        return is_upper_ascii(c) || is_lower_ascii(c);
    }
    if (strcmp(name, "upper") == 0) {
        return is_upper_ascii(c);
    }
    if (strcmp(name, "lower") == 0) {
        return is_lower_ascii(c);
    }
    if (strcmp(name, "digit") == 0) {
        return is_digit_ascii(c);
    }
    if (strcmp(name, "xdigit") == 0) {
        return is_digit_ascii(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    }
    if (strcmp(name, "space") == 0) {
        return c == ' ' || (c >= '\t' && c <= '\r');
    }
    if (strcmp(name, "print") == 0) {
        return c >= 0x20 && c <= 0x7e;
    }
    if (strcmp(name, "graph") == 0) {
        return c >= 0x21 && c <= 0x7e;
    }
    if (strcmp(name, "punct") == 0) {
        return c >= 0x21 && c <= 0x7e && !is_alnum_ascii(c);
    }
    if (strcmp(name, "cntrl") == 0) {
        return c < 0x20 || c == 0x7f;
    }
    if (strcmp(name, "blank") == 0) {
        return c == ' ' || c == '\t';
    }
    if (strcmp(name, "alnum") == 0) {
        return is_alnum_ascii(c);
    }
    return false;
}

static bool class_known(const char *name) {
    static const char *const names[] = {"alpha", "upper", "lower", "digit", "xdigit", "space", "print", "punct", "graph", "cntrl",
                                        "blank", "alnum"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (strcmp(name, names[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* build_charclass: with REG_ICASE, upper and lower are alpha */
static void add_class(Parser *p, ByteSet set, const char *name) {
    const char *used = name;
    if (p->icase && (strcmp(name, "upper") == 0 || strcmp(name, "lower") == 0)) {
        used = "alpha";
    }
    if (!class_known(used)) {
        fail(p, MSG_ECTYPE);
        return;
    }
    for (int c = 0; c < 256; ++c) {
        if (class_has(used, (unsigned char)c)) {
            set_add(set, (unsigned char)c);
        }
    }
}

/* The collation value of a range's end in the C locale (lookup_collation_sequence_value): its byte; -1 for a collating symbol
 * whose name is not one character */
static int range_end_value(const Element *elem) {
    switch (elem->type) {
    case EL_CHAR:
        return elem->c;
    case EL_COLL:
        if (strlen(elem->name) == 1) {
            return (unsigned char)elem->name[0];
        }
        return -1;
    case EL_EQUIV:
    case EL_CLASS:
        return -1;
    }
    return -1;
}

static void add_range(Parser *p, ByteSet set, const Element *start, const Element *end) {
    if (start->type == EL_EQUIV || start->type == EL_CLASS || end->type == EL_EQUIV || end->type == EL_CLASS) {
        fail(p, MSG_ERANGE);
        return;
    }
    int from = range_end_value(start);
    int to = range_end_value(end);
    if (from < 0 || to < 0) {
        fail(p, MSG_ECOLLATE);
        return;
    }
    if (from > to) {
        fail(p, MSG_ERANGE);                    /* (RE_NO_EMPTY_RANGES) */
        return;
    }
    for (int c = from; c <= to; ++c) {
        set_add(set, (unsigned char)c);
    }
}

static void add_element(Parser *p, ByteSet set, const Element *elem) {
    switch (elem->type) {
    case EL_CHAR:
        set_add(set, elem->c);
        return;
    case EL_EQUIV:
    case EL_COLL:
        /* (the C locale: an equivalence class or a collating symbol is the one character it names) */
        if (strlen(elem->name) != 1) {
            fail(p, MSG_ECOLLATE);
            return;
        }
        set_add(set, (unsigned char)elem->name[0]);
        return;
    case EL_CLASS:
        add_class(p, set, elem->name);
        return;
    }
}

/* parse_bracket_exp: after the '[' */
static int parse_bracket(Parser *p) {
    ByteSet set;
    memset(set, 0, sizeof set);
    bool non_match = false;
    bool first_round = true;
    BracketToken tok;
    size_t length = peek_bracket(p, &tok);
    if (tok.type == BT_END) {
        fail(p, MSG_BADPAT);
        return -1;
    }
    if (tok.type == BT_NON_MATCH) {
        non_match = true;
        p->pos += length;
        length = peek_bracket(p, &tok);
        if (tok.type == BT_END) {
            fail(p, MSG_BADPAT);
            return -1;
        }
    }
    if (tok.type == BT_CLOSE) {
        tok.type = BT_CHAR;                     /* (the first ']' is an ordinary character) */
    }
    for (;;) {
        Element start;
        memset(&start, 0, sizeof start);
        parse_bracket_element(p, &start, &tok, length, first_round);
        if (p->err != NULL) {
            return -1;
        }
        first_round = false;
        length = peek_bracket(p, &tok);
        bool is_range = false;
        BracketToken tok2;
        memset(&tok2, 0, sizeof tok2);
        size_t length2 = 0;
        if (start.type != EL_CLASS && start.type != EL_EQUIV) {
            if (tok.type == BT_END) {
                fail(p, MSG_EBRACK);
                return -1;
            }
            if (tok.type == BT_RANGE) {
                p->pos += length;
                length2 = peek_bracket(p, &tok2);
                if (tok2.type == BT_END) {
                    fail(p, MSG_EBRACK);
                    return -1;
                }
                if (tok2.type == BT_CLOSE) {
                    p->pos -= length;           /* (a '-' last is an ordinary character) */
                    tok.type = BT_CHAR;
                } else {
                    is_range = true;
                }
            }
        }
        if (is_range) {
            Element end;
            memset(&end, 0, sizeof end);
            parse_bracket_element(p, &end, &tok2, length2, true);
            if (p->err != NULL) {
                return -1;
            }
            length = peek_bracket(p, &tok);
            add_range(p, set, &start, &end);
        } else {
            add_element(p, set, &start);
        }
        if (p->err != NULL) {
            return -1;
        }
        if (tok.type == BT_END) {
            fail(p, MSG_EBRACK);
            return -1;
        }
        if (tok.type == BT_CLOSE) {
            break;
        }
    }
    p->pos += length;
    if (non_match) {
        for (size_t k = 0; k < sizeof set; ++k) {
            set[k] = (uint8_t)~set[k];
        }
    }
    int t = tree_new(p, TR_SET, -1, -1);
    if (t < 0) {
        return -1;
    }
    p->tree[t].set = set_new(p, set);
    return t;
}

/* build_charclass_op: \w \W \s \S */
static int class_tree(Parser *p, const char *name, bool with_underscore, bool non_match) {
    ByteSet set;
    memset(set, 0, sizeof set);
    for (int c = 0; c < 256; ++c) {
        if (class_has(name, (unsigned char)c)) {
            set_add(set, (unsigned char)c);
        }
    }
    if (with_underscore) {
        set_add(set, '_');
    }
    if (non_match) {
        for (size_t k = 0; k < sizeof set; ++k) {
            set[k] = (uint8_t)~set[k];
        }
    }
    int t = tree_new(p, TR_SET, -1, -1);
    if (t < 0) {
        return -1;
    }
    p->tree[t].set = set_new(p, set);
    return t;
}

/* fetch_number: the number of a {m,n}: -1 for none, -2 for something that is not one, at most DUP_MAX + 1 */
static long fetch_number(Parser *p, Token *tok) {
    long num = -1;
    for (;;) {
        fetch_token(p, tok);
        unsigned char c = tok->c;
        if (tok->type == TK_END) {
            return -2;
        }
        if (tok->type == TK_CLOSE_DUP || c == ',') {
            break;
        }
        if (tok->type != TK_CHAR || c < '0' || c > '9' || num == -2) {
            num = -2;
        } else if (num == -1) {
            num = c - '0';
        } else {
            num = num * 10 + (c - '0');
            if (num > DUP_MAX + 1) {
                num = DUP_MAX + 1;
            }
        }
    }
    return num;
}

/* parse_dup_op: elem (-1 for nothing) repeated by the token * + ? or {m,n} */
static int parse_dup(Parser *p, int elem, Token *tok) {
    long start = 0;
    long end = 0;
    if (tok->type == TK_OPEN_DUP) {
        end = 0;
        start = fetch_number(p, tok);
        if (start == -1) {
            if (tok->type == TK_CHAR && tok->c == ',') {
                start = 0;                      /* ({,m} is {0,m}) */
            } else {
                fail(p, MSG_BADBR);             /* ({} is wrong) */
                return -1;
            }
        }
        if (start != -2) {
            if (tok->type == TK_CLOSE_DUP) {
                end = start;
            } else if (tok->type == TK_CHAR && tok->c == ',') {
                end = fetch_number(p, tok);
            } else {
                end = -2;
            }
        }
        if (start == -2 || end == -2) {
            if (tok->type == TK_END) {
                fail(p, MSG_EBRACE);
            } else {
                fail(p, MSG_BADBR);
            }
            return -1;
        }
        if ((end != -1 && start > end) || tok->type != TK_CLOSE_DUP) {
            fail(p, MSG_BADBR);
            return -1;
        }
        long biggest = end;
        if (end == -1) {
            biggest = start;
        }
        if (biggest > DUP_MAX) {
            fail(p, MSG_ESIZE);
            return -1;
        }
    } else {
        start = 0;
        if (tok->type == TK_PLUS) {
            start = 1;
        }
        end = -1;
        if (tok->type == TK_QUESTION) {
            end = 1;
        }
    }
    fetch_token(p, tok);
    if (elem < 0) {
        return -1;
    }
    if (start == 0 && end == 0) {
        return -1;                              /* (x{0} and x{0,0} are nothing) */
    }
    int tree = -1;
    int old_tree = -1;
    if (start > 0) {
        tree = elem;
        for (long i = 2; i <= start; ++i) {
            elem = tree_copy(p, elem);
            if (elem < 0) {
                return -1;
            }
            tree = tree_new(p, TR_CONCAT, tree, elem);
            if (tree < 0) {
                return -1;
            }
        }
        if (start == end) {
            return tree;
        }
        elem = tree_copy(p, elem);              /* (copied before it is marked optional) */
        if (elem < 0) {
            return -1;
        }
        old_tree = tree;
    }
    if (p->tree[elem].type == TR_SUBEXP) {
        p->tree[elem].opt = true;
    }
    TreeType repeat = TR_ALT;
    if (end == -1) {
        repeat = TR_STAR;
    }
    tree = tree_new(p, repeat, elem, -1);
    if (tree < 0) {
        return -1;
    }
    if (end != -1) {
        for (long i = start + 2; i <= end; ++i) {
            elem = tree_copy(p, elem);
            if (elem < 0) {
                return -1;
            }
            tree = tree_new(p, TR_CONCAT, tree, elem);
            if (tree < 0) {
                return -1;
            }
            tree = tree_new(p, TR_ALT, tree, -1);
            if (tree < 0) {
                return -1;
            }
        }
    }
    if (old_tree >= 0) {
        tree = tree_new(p, TR_CONCAT, old_tree, tree);
    }
    return tree;
}

static int parse_reg_exp(Parser *p, Token *tok, int nest);

static int parse_sub_exp(Parser *p, Token *tok, int nest) {
    size_t current = p->nsub;
    p->nsub += 1;
    p->nest += 1;
    if (p->nest > POSIXRE_MAX_NEST) {
        p->too_big = true;
        fail(p, MSG_ESIZE);
        return -1;
    }
    fetch_token(p, tok);
    int tree = -1;
    if (tok->type != TK_CLOSE_SUB) {
        tree = parse_reg_exp(p, tok, nest);
        if (p->err != NULL) {
            return -1;
        }
        if (tok->type != TK_CLOSE_SUB) {
            fail(p, MSG_EPAREN);
            return -1;
        }
    }
    p->nest -= 1;
    if (current < 9) {
        p->completed |= 1u << current;
    }
    int t = tree_new(p, TR_SUBEXP, tree, -1);
    if (t < 0) {
        return -1;
    }
    p->tree[t].group = (int)current;
    return t;
}

static int parse_expression(Parser *p, Token *tok, int nest) {
    int tree = -1;
    switch (tok->type) {
    case TK_CHAR:
    case TK_CLOSE_SUB:                          /* (RE_UNMATCHED_RIGHT_PAREN_ORD: a ')' that closes nothing is ordinary) */
    case TK_CLOSE_DUP:
        tree = tree_new(p, TR_CHAR, -1, -1);
        if (tree < 0) {
            return -1;
        }
        p->tree[tree].c = tok->c;
        break;
    case TK_OPEN_SUB:
        tree = parse_sub_exp(p, tok, nest + 1);
        if (p->err != NULL) {
            return -1;
        }
        break;
    case TK_OPEN_BRACKET:
        tree = parse_bracket(p);
        if (p->err != NULL) {
            return -1;
        }
        break;
    case TK_BACKREF:
        if ((p->completed & (1u << tok->index)) == 0) {
            fail(p, MSG_ESUBREG);
            return -1;
        }
        tree = tree_new(p, TR_BACKREF, -1, -1);
        if (tree < 0) {
            return -1;
        }
        p->tree[tree].group = tok->index;
        p->backref = true;
        break;
    case TK_OPEN_DUP:
    case TK_STAR:
    case TK_PLUS:
    case TK_QUESTION:
        fail(p, MSG_BADRPT);                    /* (RE_CONTEXT_INVALID_OPS: nothing to repeat) */
        return -1;
    case TK_ANCHOR: {
        if (tok->ctx == CTX_WORD_DELIM || tok->ctx == CTX_NOT_WORD_DELIM) {
            Context first_ctx = CTX_INSIDE_WORD;
            Context last_ctx = CTX_INSIDE_NOTWORD;
            if (tok->ctx == CTX_WORD_DELIM) {
                first_ctx = CTX_WORD_FIRST;
                last_ctx = CTX_WORD_LAST;
            }
            int first = tree_new(p, TR_ANCHOR, -1, -1);
            if (first < 0) {
                return -1;
            }
            p->tree[first].ctx = first_ctx;
            int last = tree_new(p, TR_ANCHOR, -1, -1);
            if (last < 0) {
                return -1;
            }
            p->tree[last].ctx = last_ctx;
            tree = tree_new(p, TR_ALT, first, last);
            if (tree < 0) {
                return -1;
            }
        } else {
            tree = tree_new(p, TR_ANCHOR, -1, -1);
            if (tree < 0) {
                return -1;
            }
            p->tree[tree].ctx = tok->ctx;
        }
        /* (an anchor is never repeated: "^*" is a '*' with nothing before it) */
        fetch_token(p, tok);
        return tree;
    }
    case TK_PERIOD:
        tree = tree_new(p, TR_PERIOD, -1, -1);
        if (tree < 0) {
            return -1;
        }
        break;
    case TK_WORD:
    case TK_NOTWORD:
        tree = class_tree(p, "alnum", true, tok->type == TK_NOTWORD);
        if (tree < 0) {
            return -1;
        }
        break;
    case TK_SPACE:
    case TK_NOTSPACE:
        tree = class_tree(p, "space", false, tok->type == TK_NOTSPACE);
        if (tree < 0) {
            return -1;
        }
        break;
    case TK_ALT:
    case TK_END:
        return -1;
    case TK_BACKSLASH:
        fail(p, MSG_EESCAPE);
        return -1;
    }
    fetch_token(p, tok);
    while (tok->type == TK_STAR || tok->type == TK_PLUS || tok->type == TK_QUESTION || tok->type == TK_OPEN_DUP) {
        tree = parse_dup(p, tree, tok);
        if (p->err != NULL) {
            return -1;
        }
    }
    return tree;
}

static int parse_branch(Parser *p, Token *tok, int nest) {
    int tree = parse_expression(p, tok, nest);
    if (p->err != NULL) {
        return -1;
    }
    while (tok->type != TK_ALT && tok->type != TK_END && (nest == 0 || tok->type != TK_CLOSE_SUB)) {
        int expr = parse_expression(p, tok, nest);
        if (p->err != NULL) {
            return -1;
        }
        if (tree >= 0 && expr >= 0) {
            tree = tree_new(p, TR_CONCAT, tree, expr);
            if (tree < 0) {
                return -1;
            }
        } else if (tree < 0) {
            tree = expr;
        }
    }
    return tree;
}

static int parse_reg_exp(Parser *p, Token *tok, int nest) {
    uint32_t initial = p->completed;
    int tree = parse_branch(p, tok, nest);
    if (p->err != NULL) {
        return -1;
    }
    while (tok->type == TK_ALT) {
        fetch_token(p, tok);
        int branch = -1;
        if (tok->type != TK_ALT && tok->type != TK_END && (nest == 0 || tok->type != TK_CLOSE_SUB)) {
            uint32_t accumulated = p->completed;
            p->completed = initial;
            branch = parse_branch(p, tok, nest);
            if (p->err != NULL) {
                return -1;
            }
            p->completed |= accumulated;
        }
        tree = tree_new(p, TR_ALT, tree, branch);
        if (tree < 0) {
            return -1;
        }
    }
    return tree;
}

/* ---- from the tree to the automaton (regcomp.c: analyze) ---- */

/* The library's preorder and postorder walks, by the parent links, which see the changes a visit makes below the node visited. */
typedef void (*TreeVisit)(Parser *p, int t);

static void preorder(Parser *p, int root, TreeVisit visit) {
    int node = root;
    for (;;) {
        visit(p, node);
        if (p->tree[node].left >= 0) {
            node = p->tree[node].left;
            continue;
        }
        int prev = -1;
        while (p->tree[node].right == prev || p->tree[node].right < 0) {
            prev = node;
            node = p->tree[node].parent;
            if (node < 0) {
                return;
            }
        }
        node = p->tree[node].right;
    }
}

static void postorder(Parser *p, int root, TreeVisit visit) {
    int node = root;
    for (;;) {
        while (p->tree[node].left >= 0 || p->tree[node].right >= 0) {
            if (p->tree[node].left >= 0) {
                node = p->tree[node].left;
            } else {
                node = p->tree[node].right;
            }
        }
        int prev = -1;
        do {
            visit(p, node);
            if (p->tree[node].parent < 0) {
                return;
            }
            prev = node;
            node = p->tree[node].parent;
        } while (p->tree[node].right == prev || p->tree[node].right < 0);
        node = p->tree[node].right;
    }
}

/* optimize_subexps: a subexpression that is nothing but another subexpression takes its place; the inner one's positions are the
 * outer one's (subexp_map) */
static void optimize_subexps(Parser *p, int t) {
    Tree *n = &p->tree[t];
    if (n->type != TR_SUBEXP || n->left < 0 || p->tree[n->left].type != TR_SUBEXP) {
        return;
    }
    int inner = n->left;
    int other = p->tree[inner].group;
    n->left = p->tree[inner].left;
    if (n->left >= 0) {
        p->tree[n->left].parent = t;
    }
    p->subexp_map[other] = p->subexp_map[n->group];
}

/* lower_subexp: a subexpression becomes its open node, its body and its close node */
static int lower_subexp(Parser *p, int t) {
    int body = p->tree[t].left;
    int group = p->tree[t].group;
    bool opt = p->tree[t].opt;
    int open = tree_new(p, TR_OPEN, -1, -1);
    if (open < 0) {
        return -1;
    }
    int close = tree_new(p, TR_CLOSE, -1, -1);
    if (close < 0) {
        return -1;
    }
    int rest = close;
    if (body >= 0) {
        rest = tree_new(p, TR_CONCAT, body, close);
        if (rest < 0) {
            return -1;
        }
    }
    int tree = tree_new(p, TR_CONCAT, open, rest);
    if (tree < 0) {
        return -1;
    }
    p->tree[open].group = group;
    p->tree[close].group = group;
    p->tree[open].opt = opt;
    p->tree[close].opt = opt;
    return tree;
}

static void lower_subexps(Parser *p, int t) {
    if (p->err != NULL) {
        return;
    }
    int left = p->tree[t].left;
    if (left >= 0 && p->tree[left].type == TR_SUBEXP) {
        int lowered = lower_subexp(p, left);
        if (lowered < 0) {
            return;
        }
        p->tree[t].left = lowered;
        p->tree[lowered].parent = t;
    }
    int right = p->tree[t].right;
    if (right >= 0 && p->tree[right].type == TR_SUBEXP) {
        int lowered = lower_subexp(p, right);
        if (lowered < 0) {
            return;
        }
        p->tree[t].right = lowered;
        p->tree[lowered].parent = t;
    }
}

/* calc_first: the automaton's nodes are numbered in this order (children first) */
static void calc_first(Parser *p, int t) {
    Tree *n = &p->tree[t];
    if (n->type == TR_CONCAT) {
        n->first = p->tree[n->left].first;
        n->node = p->tree[n->left].node;
        return;
    }
    n->first = t;
    n->node = (int)p->nnodes;
    p->nnodes += 1;
}

static void calc_next(Parser *p, int t) {
    Tree *n = &p->tree[t];
    switch (n->type) {
    case TR_STAR:
        p->tree[n->left].next = t;
        return;
    case TR_CONCAT:
        p->tree[n->left].next = p->tree[n->right].first;
        p->tree[n->right].next = n->next;
        return;
    case TR_CHAR:
    case TR_SET:
    case TR_PERIOD:
    case TR_ANCHOR:
    case TR_BACKREF:
    case TR_ALT:
    case TR_SUBEXP:
    case TR_OPEN:
    case TR_CLOSE:
    case TR_END:
        if (n->left >= 0) {
            p->tree[n->left].next = n->next;
        }
        if (n->right >= 0) {
            p->tree[n->right].next = n->next;
        }
        return;
    }
}

/* ---- the automaton ---- */

/* The library's constraints (regex_internal.h): what an anchor asks of the characters before and after its position. A node made
 * after an anchor carries the anchor's constraint (and those of the anchors before it). */
enum {
    PREV_WORD = 0x0001,
    PREV_NOTWORD = 0x0002,
    NEXT_WORD = 0x0004,
    NEXT_NOTWORD = 0x0008,
    PREV_NEWLINE = 0x0010,
    NEXT_NEWLINE = 0x0020,
    PREV_BEGBUF = 0x0040,
    NEXT_ENDBUF = 0x0080
};

/* The library's contexts: what the character at a position is (re_string_context_at) */
enum { CX_WORD = 1, CX_NEWLINE = 2, CX_BEGBUF = 4, CX_ENDBUF = 8 };

static unsigned constraint_of(Context ctx) {
    switch (ctx) {
    case CTX_LINE_FIRST:
        return PREV_NEWLINE;
    case CTX_LINE_LAST:
        return NEXT_NEWLINE;
    case CTX_BUF_FIRST:
        return PREV_BEGBUF;
    case CTX_BUF_LAST:
        return NEXT_ENDBUF;
    case CTX_WORD_FIRST:
        return PREV_NOTWORD | NEXT_WORD;
    case CTX_WORD_LAST:
        return PREV_WORD | NEXT_NOTWORD;
    case CTX_INSIDE_WORD:
        return PREV_WORD | NEXT_WORD;
    case CTX_INSIDE_NOTWORD:
        return PREV_NOTWORD | NEXT_NOTWORD;
    case CTX_WORD_DELIM:
    case CTX_NOT_WORD_DELIM:
        return 0;                               /* (never in the automaton: they became two anchors) */
    }
    return 0;
}

typedef enum {
    NK_CHAR, NK_SET, NK_PERIOD, NK_BACKREF, NK_END,             /* (these consume a character, or end the match) */
    NK_OPEN, NK_CLOSE, NK_ALT, NK_STAR, NK_ANCHOR               /* (these consume nothing: the library's epsilon nodes) */
} NodeKind;

typedef struct Node {
    NodeKind kind;
    unsigned char c;
    int set;
    int group;
    bool opt;
    unsigned constraint;
    bool duplicated;            /* a copy made for the nodes after an anchor (duplicate_node) */
    int org;                    /* the node it is a copy of */
    int next;                   /* the node after one that consumes a character */
    int dest[2];                /* the successors of one that consumes nothing, in increasing order */
    int ndest;
} Node;

struct PosixRe {
    Node *nodes;
    size_t nnodes;
    ByteSet *sets;
    size_t nsets;
    size_t nsub;
    int *subexp_map;            /* subexpression k has the positions of subexpression subexp_map[k] */
    int init;
    bool icase;
    int *rev;                   /* the nodes that consume nothing and go to node k: rev[rev_start[k] .. rev_start[k + 1]) */
    size_t *rev_start;
};

static bool is_epsilon(const Node *node) {
    switch (node->kind) {
    case NK_OPEN:
    case NK_CLOSE:
    case NK_ALT:
    case NK_STAR:
    case NK_ANCHOR:
        return true;
    case NK_CHAR:
    case NK_SET:
    case NK_PERIOD:
    case NK_BACKREF:
    case NK_END:
        return false;
    }
    return false;
}

static bool consumes(const Node *node) {
    switch (node->kind) {
    case NK_CHAR:
    case NK_SET:
    case NK_PERIOD:
        return true;
    case NK_BACKREF:
    case NK_END:
    case NK_OPEN:
    case NK_CLOSE:
    case NK_ALT:
    case NK_STAR:
    case NK_ANCHOR:
        return false;
    }
    return false;
}

/* The node a tree node is entered by: its own, or for a concatenation its first's (node_idx). -1 after the end. */
static int node_of(const Parser *p, int t) {
    if (t < 0) {
        return -1;
    }
    return p->tree[t].node;
}

static void dest_clear(Node *node) {
    node->ndest = 0;
    node->dest[0] = -1;
    node->dest[1] = -1;
}

/* re_node_set_insert on a set of at most two */
static void dest_insert(Node *node, int v) {
    for (int d = 0; d < node->ndest; ++d) {
        if (node->dest[d] == v) {
            return;
        }
    }
    if (node->ndest == 0) {
        node->dest[0] = v;
        node->ndest = 1;
        return;
    }
    if (node->dest[0] < v) {
        node->dest[1] = v;
    } else {
        node->dest[1] = node->dest[0];
        node->dest[0] = v;
    }
    node->ndest = 2;
}

static void link_nodes(Parser *p, int t) {
    const Tree *n = &p->tree[t];
    if (n->type == TR_CONCAT) {
        return;
    }
    Node *node = &p->nfa[n->node];
    memset(node, 0, sizeof *node);
    node->next = -1;
    dest_clear(node);
    node->c = n->c;
    node->set = n->set;
    node->group = n->group;
    node->opt = n->opt;
    node->org = n->node;
    switch (n->type) {
    case TR_END:
        node->kind = NK_END;
        return;
    case TR_STAR:
    case TR_ALT: {
        if (n->type == TR_STAR) {
            node->kind = NK_STAR;
        } else {
            node->kind = NK_ALT;
        }
        int left = -1;
        int right = -1;
        if (n->left >= 0) {
            left = node_of(p, n->left);
        } else {
            left = node_of(p, n->next);
        }
        if (n->right >= 0) {
            right = node_of(p, n->right);
        } else {
            right = node_of(p, n->next);
        }
        dest_insert(node, left);                /* (re_node_set_init_2: a sorted set) */
        dest_insert(node, right);
        return;
    }
    case TR_ANCHOR:
        node->kind = NK_ANCHOR;
        node->constraint = constraint_of(n->ctx);
        dest_insert(node, node_of(p, n->next));
        return;
    case TR_OPEN:
        node->kind = NK_OPEN;
        dest_insert(node, node_of(p, n->next));
        return;
    case TR_CLOSE:
        node->kind = NK_CLOSE;
        dest_insert(node, node_of(p, n->next));
        return;
    case TR_BACKREF:
        node->kind = NK_BACKREF;
        node->next = node_of(p, n->next);
        return;
    case TR_CHAR:
        node->kind = NK_CHAR;
        node->next = node_of(p, n->next);
        return;
    case TR_SET:
        node->kind = NK_SET;
        node->next = node_of(p, n->next);
        return;
    case TR_PERIOD:
        node->kind = NK_PERIOD;
        node->next = node_of(p, n->next);
        return;
    case TR_CONCAT:
    case TR_SUBEXP:
        return;                                 /* (none is left here: subexpressions were lowered) */
    }
}

/* The automaton while the nodes after anchors are copied (regcomp.c: calc_eclosure, duplicate_node_closure) */
typedef struct {
    Node *nodes;
    size_t n;
    size_t cap;
    bool too_big;
} Nfa;

static int nfa_duplicate(Nfa *a, int org, unsigned constraint) {
    if (a->n >= 4 * (size_t)POSIXRE_MAX_NODES) {
        a->too_big = true;
        return -1;
    }
    a->nodes = xgrow(a->nodes, &a->cap, a->n + 1, sizeof *a->nodes, 64);
    int d = (int)a->n;
    a->n += 1;
    a->nodes[d] = a->nodes[org];
    a->nodes[d].constraint = constraint | a->nodes[org].constraint;
    a->nodes[d].duplicated = true;
    a->nodes[d].org = org;
    a->nodes[d].next = -1;
    dest_clear(&a->nodes[d]);
    return d;
}

/* search_duplicated_node: a copy of `org` made with `constraint`, among the copies at the end of the nodes */
static int nfa_search_duplicated(const Nfa *a, int org, unsigned constraint) {
    for (size_t idx = a->n - 1; a->nodes[idx].duplicated && idx > 0; --idx) {
        if (a->nodes[idx].org == org && a->nodes[idx].constraint == constraint) {
            return (int)idx;
        }
    }
    return -1;
}

typedef struct {
    int org_node;
    int clone_node;
    unsigned constraint;
} DupFrame;

/* duplicate_node_closure(root, root, root, constraint): the nodes after the anchor `root`, up to the first that consumes a
 * character, copied with its constraint. The library recurses on the first successor of an alternation; this keeps the second
 * on a stack, to be copied when the first is done. */
static void nfa_duplicate_closure(Nfa *a, int root, unsigned constraint_in) {
    DupFrame *stack = NULL;
    size_t cap = 0;
    size_t depth = 0;
    int org_node = root;
    int clone_node = root;
    unsigned constraint = constraint_in;
    for (;;) {
        bool done = false;
        int ndest = a->nodes[org_node].ndest;
        if (ndest == 0) {
            a->nodes[clone_node].next = a->nodes[org_node].next;
            done = true;
        } else if (ndest == 1) {
            int org_dest = a->nodes[org_node].dest[0];
            dest_clear(&a->nodes[clone_node]);
            if (org_node == root && clone_node != org_node) {
                dest_insert(&a->nodes[clone_node], org_dest);       /* (a loop back to the anchor) */
                done = true;
            } else {
                constraint |= a->nodes[org_node].constraint;
                int clone_dest = nfa_duplicate(a, org_dest, constraint);
                if (clone_dest < 0) {
                    free(stack);
                    return;
                }
                dest_insert(&a->nodes[clone_node], clone_dest);
                org_node = org_dest;
                clone_node = clone_dest;
            }
        } else {
            int org_dest = a->nodes[org_node].dest[0];
            dest_clear(&a->nodes[clone_node]);
            int clone_dest = nfa_search_duplicated(a, org_dest, constraint);
            if (clone_dest < 0) {
                clone_dest = nfa_duplicate(a, org_dest, constraint);
                if (clone_dest < 0) {
                    free(stack);
                    return;
                }
                dest_insert(&a->nodes[clone_node], clone_dest);
                stack = xgrow(stack, &cap, depth + 1, sizeof *stack, 16);
                stack[depth].org_node = org_node;
                stack[depth].clone_node = clone_node;
                stack[depth].constraint = constraint;
                depth += 1;
                org_node = org_dest;
                clone_node = clone_dest;
                continue;
            }
            dest_insert(&a->nodes[clone_node], clone_dest);         /* (an existing copy: no endless loop) */
            int second = a->nodes[org_node].dest[1];
            int clone_second = nfa_duplicate(a, second, constraint);
            if (clone_second < 0) {
                free(stack);
                return;
            }
            dest_insert(&a->nodes[clone_node], clone_second);
            org_node = second;
            clone_node = clone_second;
        }
        if (!done) {
            continue;
        }
        if (depth == 0) {
            break;
        }
        depth -= 1;
        org_node = stack[depth].org_node;
        clone_node = stack[depth].clone_node;
        constraint = stack[depth].constraint;
        int second = a->nodes[org_node].dest[1];
        int clone_second = nfa_duplicate(a, second, constraint);
        if (clone_second < 0) {
            free(stack);
            return;
        }
        dest_insert(&a->nodes[clone_node], clone_second);
        org_node = second;
        clone_node = clone_second;
    }
    free(stack);
}

typedef struct {
    int node;
    int i;
    bool incomplete;
    bool root;
} EcFrame;

/* calc_eclosure and calc_eclosure_iter, for the order in which they copy the nodes after anchors (the closures themselves are
 * plain reachability, which the matcher follows directly). The state of a node: 0 not done, -1 being done, 1 done. */
static void nfa_eclosure(Nfa *a) {
    int8_t *state = NULL;
    size_t state_cap = 0;
    size_t state_len = 0;
    EcFrame *stack = NULL;
    size_t cap = 0;
    size_t depth = 0;
    for (size_t start = 0; start < a->n && !a->too_big; ++start) {
        state = xgrow(state, &state_cap, a->n, sizeof *state, 64);
        if (state_len < a->n) {
            memset(state + state_len, 0, a->n - state_len);
            state_len = a->n;
        }
        if (state[start] != 0) {
            continue;
        }
        int enter = (int)start;
        bool enter_root = true;
        for (;;) {
            if (enter >= 0) {
                state[enter] = -1;
                const Node *node = &a->nodes[enter];
                if (node->constraint != 0 && node->ndest > 0 && !a->nodes[node->dest[0]].duplicated) {
                    nfa_duplicate_closure(a, enter, node->constraint);
                    if (a->too_big) {
                        break;
                    }
                    state = xgrow(state, &state_cap, a->n, sizeof *state, 64);
                    memset(state + state_len, 0, a->n - state_len);
                    state_len = a->n;
                }
                stack = xgrow(stack, &cap, depth + 1, sizeof *stack, 64);
                stack[depth].node = enter;
                stack[depth].i = 0;
                stack[depth].incomplete = false;
                stack[depth].root = enter_root;
                depth += 1;
                enter = -1;
            }
            if (depth == 0) {
                break;
            }
            EcFrame *top = &stack[depth - 1];
            const Node *node = &a->nodes[top->node];
            if (!is_epsilon(node) || top->i >= node->ndest) {
                int finished = top->node;
                if (top->incomplete && !top->root) {
                    state[finished] = 0;
                } else {
                    state[finished] = 1;
                }
                depth -= 1;
                if (depth > 0 && state[finished] == 0) {
                    stack[depth - 1].incomplete = true;
                }
                continue;
            }
            int edest = node->dest[top->i];
            top->i += 1;
            if (state[edest] == -1) {
                top->incomplete = true;
                continue;
            }
            if (state[edest] == 0) {
                enter = edest;
                enter_root = false;
            }
        }
        depth = 0;
    }
    free(state);
    free(stack);
}

static void parser_free(Parser *p) {
    free(p->up);
    free(p->tree);
    free(p->sets);
}

void posixre_free(PosixRe *re) {
    if (re == NULL) {
        return;
    }
    free(re->nodes);
    free(re->sets);
    free(re->subexp_map);
    free(re->rev);
    free(re->rev_start);
    free(re);
}

PosixReStatus posixre_compile(const unsigned char *pattern, size_t length, bool icase, PosixRe **out, const char **message) {
    *out = NULL;
    *message = NULL;
    const unsigned char *nul = memchr(pattern, 0, length);
    if (nul != NULL) {
        length = (size_t)(nul - pattern);
    }
    Parser p;
    memset(&p, 0, sizeof p);
    p.raw = pattern;
    p.length = length;
    p.icase = icase;
    p.up = xmalloc(length + 1);
    for (size_t i = 0; i < length; ++i) {
        if (icase) {
            p.up[i] = upper_ascii(pattern[i]);
        } else {
            p.up[i] = pattern[i];
        }
    }
    Token tok;
    fetch_token(&p, &tok);
    int tree = parse_reg_exp(&p, &tok, 0);
    int root = -1;
    if (p.err == NULL) {
        int eor = tree_new(&p, TR_END, -1, -1);
        if (eor >= 0 && tree >= 0) {
            root = tree_new(&p, TR_CONCAT, tree, eor);
        } else {
            root = eor;
        }
    }
    if (p.err == NULL && p.backref) {
        parser_free(&p);
        return POSIXRE_BACKREF;
    }
    p.subexp_map = xmalloc((p.nsub + 1) * sizeof *p.subexp_map);
    for (size_t i = 0; i < p.nsub; ++i) {
        p.subexp_map[i] = (int)i;
    }
    if (p.err == NULL) {
        preorder(&p, root, optimize_subexps);
        postorder(&p, root, lower_subexps);
    }
    if (p.err != NULL) {
        bool too_big = p.too_big;
        *message = p.err;
        free(p.subexp_map);
        parser_free(&p);
        if (too_big) {
            return POSIXRE_TOO_BIG;
        }
        return POSIXRE_ERROR;
    }
    p.nnodes = 0;
    postorder(&p, root, calc_first);
    preorder(&p, root, calc_next);
    Nfa nfa;
    memset(&nfa, 0, sizeof nfa);
    nfa.nodes = xgrow(NULL, &nfa.cap, p.nnodes, sizeof *nfa.nodes, 64);
    nfa.n = p.nnodes;
    p.nfa = nfa.nodes;
    preorder(&p, root, link_nodes);
    p.nfa = NULL;
    int init = node_of(&p, root);
    nfa_eclosure(&nfa);
    if (nfa.too_big) {
        *message = MSG_ESIZE;
        free(nfa.nodes);
        free(p.subexp_map);
        parser_free(&p);
        return POSIXRE_TOO_BIG;
    }
    PosixRe *re = xcalloc(1, sizeof *re);
    re->nsub = p.nsub;
    re->icase = icase;
    re->subexp_map = p.subexp_map;
    p.subexp_map = NULL;
    re->nodes = nfa.nodes;
    re->nnodes = nfa.n;
    re->init = init;
    re->sets = p.sets;
    re->nsets = p.nsets;
    p.sets = NULL;
    /* the steps that consume nothing, backwards (for the walk back from the end of a match) */
    re->rev_start = xcalloc(re->nnodes + 1, sizeof *re->rev_start);
    size_t nrev = 0;
    for (size_t k = 0; k < re->nnodes; ++k) {
        const Node *n = &re->nodes[k];
        for (int d = 0; d < n->ndest; ++d) {
            re->rev_start[n->dest[d] + 1] += 1;
            nrev += 1;
        }
    }
    for (size_t k = 0; k < re->nnodes; ++k) {
        re->rev_start[k + 1] += re->rev_start[k];
    }
    re->rev = xmalloc((nrev + 1) * sizeof *re->rev);
    size_t *fill = xcalloc(re->nnodes + 1, sizeof *fill);
    for (size_t k = 0; k < re->nnodes; ++k) {
        const Node *n = &re->nodes[k];
        for (int d = 0; d < n->ndest; ++d) {
            size_t to = (size_t)n->dest[d];
            re->rev[re->rev_start[to] + fill[to]] = (int)k;
            fill[to] += 1;
        }
    }
    free(fill);
    parser_free(&p);
    *out = re;
    return POSIXRE_OK;
}

size_t posixre_groups(const PosixRe *re) {
    return re->nsub;
}

/* ---- matching (regexec.c) ---- */

typedef struct {
    const PosixRe *re;
    const unsigned char *s;     /* the string, upper case with REG_ICASE */
    size_t n;
    size_t work;                /* nodes times positions looked at so far, against POSIXRE_MAX_WORK */
} Subject;

/* re_string_context_at: the string's ends count as the ends of lines (no REG_NOTBOL, REG_NOTEOL), a newline inside it does not
 * (no REG_NEWLINE) */
static unsigned context_at(const Subject *sub, long idx) {
    if (idx < 0) {
        return CX_NEWLINE | CX_BEGBUF;
    }
    if ((size_t)idx >= sub->n) {
        return CX_ENDBUF | CX_NEWLINE;
    }
    if (is_word_char(sub->s[idx])) {
        return CX_WORD;
    }
    return 0;
}

static bool prev_ok(unsigned constraint, unsigned context) {
    if ((constraint & PREV_WORD) != 0 && (context & CX_WORD) == 0) {
        return false;
    }
    if ((constraint & PREV_NOTWORD) != 0 && (context & CX_WORD) != 0) {
        return false;
    }
    if ((constraint & PREV_NEWLINE) != 0 && (context & CX_NEWLINE) == 0) {
        return false;
    }
    if ((constraint & PREV_BEGBUF) != 0 && (context & CX_BEGBUF) == 0) {
        return false;
    }
    return true;
}

static bool next_ok(unsigned constraint, unsigned context) {
    if ((constraint & NEXT_WORD) != 0 && (context & CX_WORD) == 0) {
        return false;
    }
    if ((constraint & NEXT_NOTWORD) != 0 && (context & CX_WORD) != 0) {
        return false;
    }
    if ((constraint & NEXT_NEWLINE) != 0 && (context & CX_NEWLINE) == 0) {
        return false;
    }
    if ((constraint & NEXT_ENDBUF) != 0 && (context & CX_ENDBUF) == 0) {
        return false;
    }
    return true;
}

/* Whether the node takes the character, before constraints ('.' takes a newline: RE_DOT_NEWLINE; the string has no NUL) */
static bool takes(const Subject *sub, const Node *node, unsigned char c) {
    switch (node->kind) {
    case NK_CHAR:
        return node->c == c;
    case NK_SET:
        return set_has(sub->re->sets[node->set], c);
    case NK_PERIOD:
        return true;
    case NK_BACKREF:
    case NK_END:
    case NK_OPEN:
    case NK_CLOSE:
    case NK_ALT:
    case NK_STAR:
    case NK_ANCHOR:
        return false;
    }
    return false;
}

/* The search's transitions (build_trtable, group_nodes_into_DFAstates): a node after $ takes only a newline */
static bool search_accepts(const Subject *sub, const Node *node, size_t i) {
    unsigned char c = sub->s[i];
    if (!takes(sub, node, c)) {
        return false;
    }
    unsigned constraint = node->constraint;
    if ((constraint & NEXT_NEWLINE) != 0 && c != '\n') {
        return false;
    }
    if ((constraint & NEXT_ENDBUF) != 0) {
        return false;
    }
    if ((constraint & NEXT_WORD) != 0 && !is_word_char(c)) {
        return false;
    }
    if ((constraint & NEXT_NOTWORD) != 0 && is_word_char(c)) {
        return false;
    }
    return true;
}

/* check_node_accept, for the subexpressions */
static bool node_accepts(const Subject *sub, const Node *node, size_t i) {
    if (!takes(sub, node, sub->s[i])) {
        return false;
    }
    if (node->constraint == 0) {
        return true;
    }
    return next_ok(node->constraint, context_at(sub, (long)i));
}

/* check_halt_node_context */
static bool halts(const Subject *sub, const Node *node, size_t i) {
    if (node->kind != NK_END) {
        return false;
    }
    if (node->constraint == 0) {
        return true;
    }
    return next_ok(node->constraint, context_at(sub, (long)i));
}

static bool bit_has(const uint64_t *set, int k) {
    return ((set[k >> 6] >> (k & 63)) & 1u) != 0;
}

static void bit_add(uint64_t *set, int k) {
    set[k >> 6] |= (uint64_t)1 << (k & 63);
}

static void bit_del(uint64_t *set, int k) {
    set[k >> 6] &= ~((uint64_t)1 << (k & 63));
}

/* A state of the library's automaton at position i: everything reachable from `set` by steps that consume nothing (its
 * closures), less the nodes whose constraint on the character before fails (create_cd_newstate). `stack` has room for nnodes. */
static void make_state(const Subject *sub, uint64_t *set, int *stack, size_t i) {
    const PosixRe *re = sub->re;
    size_t depth = 0;
    for (size_t k = 0; k < re->nnodes; ++k) {
        if (bit_has(set, (int)k) && is_epsilon(&re->nodes[k])) {
            stack[depth] = (int)k;
            depth += 1;
        }
    }
    while (depth > 0) {
        depth -= 1;
        const Node *u = &re->nodes[stack[depth]];
        for (int d = 0; d < u->ndest; ++d) {
            int v = u->dest[d];
            if (bit_has(set, v)) {
                continue;
            }
            bit_add(set, v);
            if (is_epsilon(&re->nodes[v])) {
                stack[depth] = v;
                depth += 1;
            }
        }
    }
    unsigned context = context_at(sub, (long)i - 1);
    for (size_t k = 0; k < re->nnodes; ++k) {
        unsigned constraint = re->nodes[k].constraint;
        if (constraint != 0 && bit_has(set, (int)k) && !prev_ok(constraint, context)) {
            bit_del(set, (int)k);
        }
    }
}

/* The same for the search over all starts at once: every node holds the leftmost start whose state has it (-1 for none). */
static void make_state_starts(const Subject *sub, long *start, int *stack, bool *queued, size_t i) {
    const PosixRe *re = sub->re;
    size_t depth = 0;
    for (size_t k = 0; k < re->nnodes; ++k) {
        if (start[k] >= 0 && is_epsilon(&re->nodes[k])) {
            stack[depth] = (int)k;
            depth += 1;
            queued[k] = true;
        }
    }
    while (depth > 0) {
        depth -= 1;
        int at = stack[depth];
        queued[at] = false;
        const Node *u = &re->nodes[at];
        for (int d = 0; d < u->ndest; ++d) {
            int v = u->dest[d];
            if (start[v] >= 0 && start[v] <= start[at]) {
                continue;
            }
            start[v] = start[at];
            if (is_epsilon(&re->nodes[v]) && !queued[v]) {
                stack[depth] = v;
                depth += 1;
                queued[v] = true;
            }
        }
    }
    unsigned context = context_at(sub, (long)i - 1);
    for (size_t k = 0; k < re->nnodes; ++k) {
        unsigned constraint = re->nodes[k].constraint;
        if (constraint != 0 && start[k] >= 0 && !prev_ok(constraint, context)) {
            start[k] = -1;
        }
    }
}

typedef enum { FOUND, NOT_FOUND, OVER_LIMIT } Outcome;

/* The leftmost start from `from` on that has a match, and the longest match from it (re_search_internal, check_matching) */
static Outcome search(Subject *sub, size_t from, long *match_start, long *match_end) {
    const PosixRe *re = sub->re;
    size_t m = re->nnodes;
    long *cur = xmalloc(m * sizeof *cur);
    long *nxt = xmalloc(m * sizeof *nxt);
    int *stack = xmalloc(m * sizeof *stack);
    bool *queued = xcalloc(m, sizeof *queued);
    for (size_t k = 0; k < m; ++k) {
        cur[k] = -1;
    }
    long best_start = -1;
    long best_end = -1;
    Outcome outcome = NOT_FOUND;
    for (size_t i = from; i <= sub->n; ++i) {
        sub->work += m;
        if (sub->work > POSIXRE_MAX_WORK) {
            outcome = OVER_LIMIT;
            break;
        }
        if (best_start < 0 && cur[re->init] < 0) {
            cur[re->init] = (long)i;
        }
        make_state_starts(sub, cur, stack, queued, i);
        for (size_t k = 0; k < m; ++k) {
            long reached = cur[k];
            if (reached < 0 || !halts(sub, &re->nodes[k], i)) {
                continue;
            }
            if (best_start < 0 || reached < best_start) {
                best_start = reached;
                best_end = (long)i;
            } else if (reached == best_start) {
                best_end = (long)i;
            }
        }
        if (i == sub->n) {
            break;
        }
        bool any = false;
        for (size_t k = 0; k < m; ++k) {
            nxt[k] = -1;
        }
        for (size_t k = 0; k < m; ++k) {
            long start = cur[k];
            if (start < 0) {
                continue;
            }
            if (best_start >= 0 && start > best_start) {
                continue;                       /* (a later start loses to the one found) */
            }
            const Node *u = &re->nodes[k];
            if (!consumes(u) || !search_accepts(sub, u, i)) {
                continue;
            }
            if (nxt[u->next] < 0 || start < nxt[u->next]) {
                nxt[u->next] = start;
            }
            any = true;
        }
        long *swap = cur;
        cur = nxt;
        nxt = swap;
        if (!any && best_start >= 0) {
            break;
        }
    }
    free(cur);
    free(nxt);
    free(stack);
    free(queued);
    if (outcome == OVER_LIMIT) {
        return OVER_LIMIT;
    }
    if (best_start < 0) {
        return NOT_FOUND;
    }
    *match_start = best_start;
    *match_end = best_end;
    return FOUND;
}

typedef struct {
    long so, eo;
} Span;

/* update_regs */
static void update_regs(const Node *node, Span *regs, Span *prev, size_t nmatch, long idx) {
    if (node->kind == NK_OPEN) {
        size_t reg = (size_t)node->group + 1;
        if (reg < nmatch) {
            regs[reg].so = idx;
            regs[reg].eo = -1;
        }
        return;
    }
    if (node->kind != NK_CLOSE) {
        return;
    }
    size_t reg = (size_t)node->group + 1;
    if (reg >= nmatch) {
        return;
    }
    if (regs[reg].so < idx) {
        regs[reg].eo = idx;
        memcpy(prev, regs, nmatch * sizeof *regs);       /* (a match that is not empty is taken at once) */
        return;
    }
    if (node->opt && prev[reg].so != -1) {
        /* an empty match of an optional subexpression, not its first: the registers go back, the ones inside it too */
        memcpy(regs, prev, nmatch * sizeof *regs);
        return;
    }
    regs[reg].eo = idx;
}

typedef enum { WALK_DONE, WALK_PRUNED, WALK_FAILED, WALK_LIMIT } WalkResult;

/* The subexpressions of the match [so, eo] (prune_impossible_nodes, then set_regs). WALK_PRUNED: no node at the start can reach
 * the end (the library then tries the next start); WALK_FAILED: the walk found no way (regexec then says there is no match). */
static WalkResult walk(Subject *sub, long so, long eo, Span *regs, size_t nmatch) {
    const PosixRe *re = sub->re;
    size_t m = re->nnodes;
    size_t words = (m + 63) / 64;
    size_t rows = (size_t)(eo - so) + 1;
    if (words > POSIXRE_MAX_WORK / 16 / rows) {
        return WALK_LIMIT;
    }
    sub->work += rows * m;
    if (sub->work > POSIXRE_MAX_WORK) {
        return WALK_LIMIT;
    }
    uint64_t *reach = xcalloc(rows * words, sizeof *reach);      /* the states from the start (the library's state_log) */
    uint64_t *live = xcalloc(rows * words, sizeof *live);        /* the sifted states: those nodes that lead to the last node */
    uint64_t *leads = xcalloc(words, sizeof *leads);
    int *stack = xmalloc((m + 1) * sizeof *stack);
    bit_add(reach, re->init);
    make_state(sub, reach, stack, (size_t)so);
    for (size_t k = 0; k + 1 < rows; ++k) {
        const uint64_t *here = reach + k * words;
        uint64_t *there = reach + (k + 1) * words;
        for (size_t u = 0; u < m; ++u) {
            const Node *node = &re->nodes[u];
            if (bit_has(here, (int)u) && consumes(node) && search_accepts(sub, node, (size_t)so + k)) {
                bit_add(there, node->next);
            }
        }
        make_state(sub, there, stack, (size_t)so + k + 1);
    }
    /* the last node: the first end in the last state that holds there (check_halt_state_context) */
    int last_node = -1;
    const uint64_t *final = reach + (rows - 1) * words;
    for (size_t u = 0; u < m; ++u) {
        if (bit_has(final, (int)u) && halts(sub, &re->nodes[u], (size_t)eo)) {
            last_node = (int)u;
            break;
        }
    }
    WalkResult result = WALK_FAILED;
    bool pruned = last_node < 0;
    /* sift_states_backward: the nodes that consume the character to a sifted node, or are the last node, and the nodes of the state
     * whose closure has one of those (the closure goes through nodes the state does not have) */
    for (size_t k = rows; k-- > 0 && !pruned;) {
        const uint64_t *here = reach + k * words;
        uint64_t *alive = live + k * words;
        size_t pos = (size_t)so + k;
        size_t depth = 0;
        memset(leads, 0, words * sizeof *leads);
        if (k + 1 == rows) {
            bit_add(alive, last_node);
            bit_add(leads, last_node);
            stack[depth] = last_node;
            depth += 1;
        } else {
            const uint64_t *after = live + (k + 1) * words;
            for (size_t u = 0; u < m; ++u) {
                const Node *node = &re->nodes[u];
                if (bit_has(here, (int)u) && consumes(node) && node_accepts(sub, node, pos) && bit_has(after, node->next)) {
                    bit_add(alive, (int)u);
                    bit_add(leads, (int)u);
                    stack[depth] = (int)u;
                    depth += 1;
                }
            }
        }
        if (depth == 0) {
            pruned = true;
            break;
        }
        while (depth > 0) {
            depth -= 1;
            int x = stack[depth];
            for (size_t r = re->rev_start[x]; r < re->rev_start[x + 1]; ++r) {
                int from = re->rev[r];
                if (bit_has(leads, from)) {
                    continue;
                }
                bit_add(leads, from);
                stack[depth] = from;
                depth += 1;
                if (bit_has(here, from)) {
                    bit_add(alive, from);
                }
            }
        }
    }
    free(reach);
    free(leads);
    if (pruned) {
        free(live);
        free(stack);
        return WALK_PRUNED;
    }
    /* set_regs and proceed_next_node: at each choice the first successor in the sifted state, except that when the walk has been
     * at the first one since it last consumed a character, the second (so that "(a*)*" does not go round forever) */
    uint64_t *visited = xcalloc(words, sizeof *visited);
    Span *prev = xmalloc(nmatch * sizeof *prev);
    memcpy(prev, regs, nmatch * sizeof *regs);
    long idx = so;
    int cur = re->init;
    size_t steps = 0;
    size_t step_limit = rows * (m + 1) * 4 + 16;
    for (;;) {
        if (idx > eo) {
            result = WALK_DONE;
            break;
        }
        steps += 1;
        if (steps > step_limit) {
            result = WALK_LIMIT;
            break;
        }
        const Node *node = &re->nodes[cur];
        update_regs(node, regs, prev, nmatch, idx);
        if (idx == eo && cur == last_node) {
            result = WALK_DONE;
            break;
        }
        const uint64_t *alive = live + (size_t)(idx - so) * words;
        int dest = -1;
        if (is_epsilon(node)) {
            bit_add(visited, cur);
            for (int d = 0; d < node->ndest; ++d) {
                int candidate = node->dest[d];
                if (!bit_has(alive, candidate)) {
                    continue;
                }
                if (dest < 0) {
                    dest = candidate;
                    continue;
                }
                if (bit_has(visited, dest)) {
                    dest = candidate;
                }
                break;
            }
        } else if (consumes(node) && idx < (long)sub->n && node_accepts(sub, node, (size_t)idx)) {
            dest = node->next;
            idx += 1;
            memset(visited, 0, words * sizeof *visited);
        }
        if (dest < 0) {
            result = WALK_FAILED;
            break;
        }
        cur = dest;
    }
    free(visited);
    free(prev);
    free(live);
    free(stack);
    return result;
}

PosixReResult posixre_exec(const PosixRe *re, const unsigned char *subject, size_t length, size_t nmatch, long *starts, long *ends) {
    const unsigned char *nul = memchr(subject, 0, length);
    if (nul != NULL) {
        length = (size_t)(nul - subject);
    }
    unsigned char *s = xmalloc(length + 1);
    for (size_t i = 0; i < length; ++i) {
        if (re->icase) {
            s[i] = upper_ascii(subject[i]);
        } else {
            s[i] = subject[i];
        }
    }
    Subject sub = {re, s, length, 0};
    size_t used = nmatch;
    if (used > re->nsub + 1) {
        used = re->nsub + 1;
    }
    Span *regs = xmalloc((used + 1) * sizeof *regs);
    PosixReResult result = POSIXRE_NO_MATCH;
    size_t from = 0;
    long so = -1;
    long eo = -1;
    for (;;) {
        Outcome outcome = search(&sub, from, &so, &eo);
        if (outcome == OVER_LIMIT) {
            result = POSIXRE_LIMIT;
            break;
        }
        if (outcome == NOT_FOUND) {
            result = POSIXRE_NO_MATCH;
            break;
        }
        regs[0].so = so;
        regs[0].eo = eo;
        for (size_t k = 1; k < used; ++k) {
            regs[k].so = -1;
            regs[k].eo = -1;
        }
        if (used <= 1) {
            result = POSIXRE_MATCH;
            break;
        }
        WalkResult walked = walk(&sub, so, eo, regs, used);
        if (walked == WALK_PRUNED) {
            from = (size_t)so + 1;              /* (the library goes on to the next start) */
            if (from > length) {
                result = POSIXRE_NO_MATCH;
                break;
            }
            continue;
        }
        if (walked == WALK_LIMIT) {
            result = POSIXRE_LIMIT;
            break;
        }
        if (walked == WALK_FAILED) {
            result = POSIXRE_NO_MATCH;
            break;
        }
        /* (the library counts from the start of the match and adds it back where a start was set, to the end as well: a
         * subexpression opened and never closed ends one before the match) */
        for (size_t k = 0; k < used; ++k) {
            if (regs[k].so != -1 && regs[k].eo == -1) {
                regs[k].eo = so - 1;
            }
        }
        for (size_t k = 0; k + 1 < used; ++k) {
            size_t to = (size_t)re->subexp_map[k];
            if (to != k && to + 1 < used) {
                regs[k + 1] = regs[to + 1];
            }
        }
        result = POSIXRE_MATCH;
        break;
    }
    if (result == POSIXRE_MATCH) {
        for (size_t k = 0; k < used; ++k) {
            starts[k] = regs[k].so;
            ends[k] = regs[k].eo;
        }
    }
    free(regs);
    free(s);
    return result;
}
