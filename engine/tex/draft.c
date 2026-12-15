/* Draft mode (--draft, docs/tex-core-roadmap.md 5.28): an undefined control sequence is drawn in red where it stood.
 *
 * pdfTeX draws nothing for an undefined control sequence: it reports the error and skips the token. A user who edits with a live
 * preview passes through undefined names (\alp on the way to \alpha) and wants the page to show the half-written command. With the
 * switch on, main_control, which met the token as a command to execute (mouth.c: expand_for_draft hands it over after the error
 * has been reported as always), calls draft_mark. Everything else is as without the switch: the error, its context lines, the
 * error count and the status of the build. The error raises TeX's history to HISTORY_MESSAGE only (expand.c, error_end_undefined;
 * tex.h): a build whose errors were all of this kind is committed (rec_build.c, build_failed), and any other error fails it.
 *
 * Where a mark is drawn is decided by the mode the main loop is in:
 *   horizontal mode, restricted or not   the name as character nodes of the current font, between a push and a pop of colour stack 0
 *   math mode                            the same list packed in a box, which is the nucleus of an ord noad (as \hbox{...} in math)
 *   a discretionary list                 nothing: a whatsit there is an "Improper discretionary list" error, which the mark must not add
 *   vertical mode                        nothing: a letter would start a paragraph and run \everypar, which in a preamble is an
 *                                        error of its own and elsewhere may typeset; a mark must not add errors or leave the page
 * The expander and the scanners (\edef, a number, a file name, \csname, a macro argument, an alignment preamble, \write at shipout)
 * never ask for a mark: their fetches do not set draft_fetch, so they get the skipped token of TeX. No macro and no package is
 * named here: the colour is a \pdfcolorstack push of a literal, which is a primitive of the engine. */
#include "tex.h"
#include "font.h"

enum { DRAFT_MARK_CHARS_MAX = 256 };    /* characters drawn for one name; a longer name is cut */

/* The literal pushed on colour stack 0: red for filling and stroking. */
static const Token DRAFT_RED[] = {
    TOK_CHAR(CAT_OTHER, '1'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, '0'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, '0'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, 'r'), TOK_CHAR(CAT_OTHER, 'g'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, '1'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, '0'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, '0'), TOK_CHAR(CAT_SPACER, ' '),
    TOK_CHAR(CAT_OTHER, 'R'), TOK_CHAR(CAT_OTHER, 'G'),
};

enum { DRAFT_COLOUR_STACK = 0 };

/* Appends to `list` the character nodes of the name of `name` as print_cs would print it, without the escape character, in font
 * `f`. The escape character is left out because what a font has at its code depends on the font's encoding: in the Computer
 * Modern text fonts code 92 is an opening quotation mark, and `\alp` came out as "alp with a wrong glyph in front. The colour says
 * that it is a command. A character the font does not have is skipped as in the main loop, with its "Missing character" line.
 * Returns the number of character nodes appended. */
static size_t draft_chars(TexState *s, long f, const Font *font, NameId name, NodeVec *list) {
    StrBuf *text = sb_new(s);
    StrBuf *outer = s->capture;
    s->capture = text;
    print_cs_plain(s, name);
    size_t printed_length = text->length;
    /* what print_cs_plain put in front of a control sequence that is not an active character: the escape character as printed */
    size_t escape_length = 0;
    long escape = (long)cell_get(s, CELL(REGION_INT, INT_ESCAPECHAR));
    bool has_escape = name >= NAME_SINGLE_BASE && escape >= 0 && escape < 256;
    if (has_escape) {
        print_code(s, (int)escape);
        escape_length = text->length - printed_length;
    }
    s->capture = outer;
    size_t drawn = 0;
    size_t length = printed_length;
    if (length > DRAFT_MARK_CHARS_MAX + escape_length) {
        length = DRAFT_MARK_CHARS_MAX + escape_length;
    }
    for (size_t i = escape_length; i < length; ++i) {
        int c = text->data[i];
        bool in_range = c >= font->bc && c <= font->ec;
        const CharInfo *info = NULL;
        if (in_range) {
            info = font_info_of(font, c);
        }
        if (!info || !info->exists) {
            char_warning(s, f, c);
            continue;
        }
        nv_push(list, char_node(s, f, c));
        drawn += 1;
    }
    sb_free(s, text);
    return drawn;
}

void draft_mark(TexState *s, NameId name) {
    int mode_id = abs(s->mode);
    if (mode_id == VMODE_ID) {
        return;
    }
    if (s->cur_group == DISC_GROUP) {
        return;                         /* a discretionary list holds no whatsit: the mark would be an "Improper discretionary list" */
    }
    long f = cur_font(s);
    const Font *font = font_of(s, f);
    if (font->bc > font->ec) {
        return;                         /* \nullfont, or any font without characters: nothing to draw, and no line for each character it lacks */
    }
    NodeVec list = {0};
    size_t drawn = draft_chars(s, f, font, name, &list);
    if (drawn == 0) {
        nv_free(&list);
        return;
    }
    TokList *red = toklist_new(DRAFT_RED, sizeof DRAFT_RED / sizeof DRAFT_RED[0]);
    Node *push = pdf_colorstack_push_node(s, DRAFT_COLOUR_STACK, red);
    Node *pop = pdf_colorstack_pop_node(s, DRAFT_COLOUR_STACK);
    if (mode_id == HMODE_ID) {
        tail_append(s, push);
        for (size_t i = 0; i < list.count; ++i) {
            Node *node = list.items[i];
            tail_append(s, node);
        }
        list.count = 0;                 /* the nodes belong to the current list now */
        nv_free(&list);
        tail_append(s, pop);
        return;
    }
    /* math mode: \hbox{push chars pop} as the nucleus of an ord noad */
    NodeVec boxed = {0};
    nv_push(&boxed, push);
    for (size_t i = 0; i < list.count; ++i) {
        Node *node = list.items[i];
        nv_push(&boxed, node);
    }
    list.count = 0;
    nv_free(&list);
    nv_push(&boxed, pop);
    Node *box = hpack(s, &boxed, 0, ADDITIONAL, NULL);
    nv_free(&boxed);
    Node *noad = new_noad_node(&s->nodes, N_ORD);
    noad->noad->nucleus.type = MF_SUB_BOX;
    noad->noad->nucleus.box = box;
    tail_append(s, noad);
}
