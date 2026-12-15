/* Nodes and node lists (docs/tex-core-roadmap.md, 4.2).
 *
 * A node is immutable once it has been shared. Nodes are reference counted; a list that is no
 * longer being built is a NodeList (an immutable counted array of nodes, also reference counted)
 * so that a box can be held by a register, the save stack and the execution records at once
 * without copying. Lists under construction are NodeVecs owned by one nest level.
 *
 * Ownership: every pointer stored in a Node, NodeList or NodeVec owns one reference. A box held
 * by a BOX cell is held through the holder table (state.h, TokTable) which owns one reference
 * of its own; the table's counts say who holds the entry (cells, save stack, records).
 * Box nodes in the table are interned by structure (node_equal), so equal boxes have equal
 * indices and the incremental model compares them as values. */
#ifndef NUTEX_TEX_NODE_H
#define NUTEX_TEX_NODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "toks.h"

/* TeX's node types, in TeX's numbering (\lastnodetype is type+1). */
enum { N_HLIST = 0, N_VLIST, N_RULE, N_INS, N_MARK, N_ADJUST, N_LIGATURE, N_DISC, N_WHATSIT, N_MATH,
       N_GLUE, N_KERN, N_PENALTY, N_UNSET, N_CHAR = 100 };
enum { SUB_NORMAL = 0, SUB_EXPLICIT = 1, SUB_ACC_KERN = 2, SUB_MARGIN = 3,   /* SUB_MARGIN: pdfTeX's margin kern: a = 0 left, 1 right; font and chr hold the character it was computed from */
       SUB_COND_MATH_GLUE = 98, SUB_MU_GLUE = 99,
       SUB_A_LEADERS = 100, SUB_C_LEADERS = 101, SUB_X_LEADERS = 102 };
enum { WS_OPEN, WS_WRITE, WS_CLOSE, WS_SPECIAL, WS_LANGUAGE,
       WS_PDF_LITERAL, WS_PDF_SAVE, WS_PDF_RESTORE, WS_PDF_SETMATRIX,
       WS_PDF_COLORSTACK,
       WS_PDF_REFOBJ,          /* a = the object number */
       WS_PDF_ANNOT,           /* a = the object number, width/height/depth the rule specification (NULL_FLAG = running), toks = the content */
       WS_PDF_STARTLINK,       /* a = the object number of the first annotation, b = 1 for a user action, text = name SOH attr SOH action, dimensions as ANNOT */
       WS_PDF_ENDLINK,
       WS_PDF_RUNNINGLINK,     /* a = 1: \\pdfrunninglinkon, 0: off */
       WS_PDF_DEST,            /* a = the number or -1, text = the name, b = type | 0x100 with a zoom (shift), dimensions for fitr */
       WS_PDF_SAVEPOS,         /* pdfTeX (M8): a (shipout flag in b, mode in a, tokens), and three without data but the matrix tokens */
       WS_NATIVE_WORD,         /* XeTeX: font, text (UTF-8) and its measure (native.h) */
       WS_NATIVE_GLYPH };      /* XeTeX: font and glyph id (chr) (native.h) */
enum { RULE_FORM = 1, RULE_IMAGE = 2 };   /* subtypes of a rule node: pdfTeX's \\pdfrefxform and \\pdfrefximage are boxes the size of the form or image; a = the object number */
enum { GLUE_NORMAL, GLUE_STRETCHING, GLUE_SHRINKING };
#define NULL_FLAG (-0x40000000L)        /* a running rule dimension */

typedef struct Node Node;
typedef struct NodeList NodeList;
struct Noad;

/* Where the material of each source line begins in a box's list, for cursor sync (sync.c; docs/tex-core-roadmap.md 5.90): n pairs,
 * at[2k] the index in the box's list (increasing) and at[2k + 1] the id of the line (a line id of the recorder, record.c rec_sync_id,
 * whose LINE cell holds the line's number in the source being built). Owned by its node, immutable once the node is made; part of
 * the node's identity (node_equal), which an edit above the line does not change, as the id moves with its line. */
/* After the pairs, ncol column entries (5.91): at[2n + 2k] an index in the list of a character or ligature node (increasing) and
 * at[2n + 2k + 1] its column word (sync.c: the byte in its source line where it was read, SYNC_COL_INEXACT for material made by a
 * macro, SYNC_COL_NONE for none), kept only where sync_col_next would not predict it. */
typedef struct NodeSync { uint32_t n; uint32_t ncol; uint32_t at[]; } NodeSync;
#define SYNC_COL_NONE UINT32_MAX
#define SYNC_COL_INEXACT 0x80000000u
/* a copy of the n pairs and ncol column entries, or NULL when n is 0 */
NodeSync *node_sync_new(const uint32_t *pairs, uint32_t n, const uint32_t *cols, uint32_t ncol);
static inline size_t node_sync_words(const NodeSync *t) { return 2 * (size_t)t->n + 2 * (size_t)t->ncol; }

/* The allocation registry: every live node and list is on it, so that a fatal error (a longjmp out of a command
 * that held nodes in its locals) cannot leak them. It is owned by the interpreter state (TexState.nodes);
 * every node remembers its registry. */
typedef struct NodeSlab NodeSlab;
typedef struct NodeRegistry { long live_nodes; NodeSlab *slabs, *partial; NodeList *all_lists; bool unwound; } NodeRegistry;

struct NodeList {
    uint32_t refs, count, hash, room;
    bool page_block;
    NodeList *prev, *next, *prefix;
    NodeRegistry *reg;
    Node **items;
    Node *storage[];
};
enum { PAGE_LIST_ROOM = 96 };

struct Node {
    NodeRegistry *reg;
    uint32_t refs, hash;
    uint32_t epoch;             /* node_memory_exhausted's mark (page.c) */
    bool hashed;
    uint8_t type, subtype, glue_sign, glue_order;
    bool shared;                /* a leaf node shared by every list that has one (build.c, shared_leaf; 5.78) */
    uint16_t font;              /* N_CHAR, N_LIGATURE */
    uint16_t slot;
    uint16_t chr;
    int32_t width, height, depth, shift;
    int32_t a, b;               /* penalty value / float cost / mark class / write stream; glue: b is the spec index and a = 1
                                   when TeX's spec would be a fresh zero spec rather than the shared zero_glue (short_display) */
    double glue_set;
    NodeList *list, *list2;     /* box contents, insert and vadjust material, discretionary pre- and post-break, ligature chars */
    Node *leader;               /* the box or rule of a leaders glue node */
    TokList *toks;              /* mark, \write, \special */
    char *text;                 /* \openout file name */
    struct Noad *noad;          /* math (M6): the fields of a noad or choice node; NULL for every other node */
    NodeSync *sync;             /* an hlist: where each source line's material begins in `list` (5.90); NULL for none */
};

struct NodeSlab {
    NodeSlab *prev, *next, *partial_prev, *partial_next;
    uint64_t used;
    Node slots[64];
};

typedef struct { Node **items; size_t count, cap; } NodeVec;

/* how many nodes a box holds */
static inline uint32_t box_list_count(const Node *box) {
    if (box->list == NULL) {
        return 0;
    }
    return box->list->count;
}

/* ---- math (M6) ----
 * A noad is a Node of one of the types below (TeX's numbering: unset_node + 1 ...) with a Noad hanging off it. Noads live
 * only in math lists under construction and while a list is converted, so they are never interned or shared; a list under
 * construction is a NodeVec of nodes and noads, a finished mlist a NodeList. The three fields of a noad are TeX's
 * nucleus, supscr and subscr; a fraction uses supscr and subscr as numerator and denominator. */
enum { N_STYLE = 14, N_CHOICE, N_ORD, N_OP, N_BIN, N_REL, N_OPEN, N_CLOSE, N_PUNCT, N_INNER, N_RADICAL, N_FRACTION,
       N_UNDER, N_OVER, N_ACCENT, N_VCENTER, N_LEFT, N_RIGHT };
enum { MF_EMPTY = 0, MF_MATH_CHAR, MF_SUB_BOX, MF_SUB_MLIST, MF_MATH_TEXT_CHAR };
/* A math character is a family (0..15, or 0..255 in a Unicode document: XeTeX's families) and a character (0..255, or any Unicode
 * scalar value in a Unicode document); a delimiter has two of them, its small and its large variant. */
typedef struct { uint8_t type, fam; uint32_t chr; NodeList *list; Node *box; } NoadField;
typedef struct { uint8_t sfam, lfam; uint32_t schr, lchr; } Delim;
typedef struct Noad {
    NoadField nucleus, supscr, subscr;
    NoadField accent;           /* accent_chr */
    Delim ldel, rdel;           /* left_delimiter, right_delimiter; a left or right noad keeps its delimiter in ldel */
    int32_t thickness;          /* fractions */
    NodeList *choice[4];        /* choice nodes: the display, text, script and scriptscript mlists */
    NodeVec hl;                 /* new_hlist while a list is being converted */
    uint32_t col;               /* the column word (sync.c, 5.91) of the token that made a math character's noad, else SYNC_COL_NONE */
} Noad;
/* The columns of the characters of a converted formula's outer list (math_to_hlist, 5.91): pairs (index, column word). */
typedef struct MathCols { uint32_t *at; uint32_t n, cap; } MathCols;
#define LIMITS_DEFAULT 0        /* subtype of an op noad: \displaylimits, \limits, \nolimits */
#define LIMITS_ON 1
#define LIMITS_OFF 2
#define MIDDLE_NOAD 1           /* subtype of a right noad made by \middle */
#define ACCENT_FIXED 1          /* subtype bits of an accent noad (XeTeX's \Umathaccent fixed and bottom): it does not grow, */
#define ACCENT_BOTTOM 2         /* it goes under the accentee */
#define DEFAULT_CODE 0x40000000L   /* the thickness of \over */
Node *new_noad_node(NodeRegistry *reg, int type);
void noad_field_free(NoadField *f);

Node *node_new(NodeRegistry *reg, int type);
Node *node_retain(Node *n);
void node_release(Node *n);
Node *node_clone(const Node *n);        /* a shallow copy with refs = 1, sharing lists */
uint32_t node_hash(Node *n);
bool node_equal(const Node *a, const Node *b);
void node_note_unwind(NodeRegistry *reg);        /* a fatal error unwound the stack: live nodes may be unreachable garbage now */
bool node_unwound(const NodeRegistry *reg);
long node_sweep(NodeRegistry *reg);              /* frees every node and list still allocated; returns how many nodes there were */

/* Shares prefix's contiguous storage when extending it, otherwise starts a new block.
 * Takes the suffix references; room is only allocated at a block's start. */
NodeList *nodelist_extend(NodeList *prefix, Node **suffix, size_t n, uint32_t room);
NodeList *nodelist_retain(NodeList *l);
void nodelist_release(NodeList *l);
bool nodelist_equal(const NodeList *a, const NodeList *b);

void nv_push(NodeVec *v, Node *n);       /* takes the reference */
void nv_free(NodeVec *v);                /* releases every node and frees the array */
void nv_clear(NodeVec *v);               /* releases every node, keeps the array */
NodeList *nv_freeze(NodeVec *v);         /* moves the nodes into a new list (NULL if empty); v is left empty */
NodeList *nv_freeze_range(NodeVec *v, size_t from);   /* the nodes from index `from` on */
void nv_append_list(NodeVec *v, const NodeList *l);   /* pushes retained references to the items of l */
NodeList *nodelist_from_nodes(Node **items, size_t count);   /* the registry is that of the first node */   /* takes the references */

#endif
