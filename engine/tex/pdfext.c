/* pdfTeX's extensions that the packages of M11 ask for (docs/tex-core-roadmap.md 5.17): colour stacks first, then objects, forms,
 * images, annotations, links, destinations, outlines and saved positions.
 *
 * Colour stacks. \pdfcolorstackinit makes a stack at once (a global effect: the PSEUDO cells PS_CSTACK_COUNT and, per stack n, the
 * cells PS_CSTACK_BASE + 2n and + 2n + 1). \pdfcolorstack makes a whatsit; what it does is decided when the page is shipped.
 * A stack is a chain of nodes of the identity table (hyph.c: kind HK_CSTACK, flags = bit 0 "page" and bits 1-2 the literal mode,
 * data = the colour string): the initial node of the stack, its parent for nothing; "push" makes a child, "set" a sibling of the
 * current node, "pop" goes to the parent. The cells hold node ids, so a stack that has been pushed on one page is still pushed on
 * the next, exactly as pdfTeX's colour stacks are, and a build that replays a page applies the same changes. */
#include "tex.h"
#include "pdfout.h"
#include "pdfimage.h"
#include "xepic.h"

#include <string.h>

enum { CSF_PAGE = 1 };

static Value psv(TexState *s, uint32_t i) { return cell_get(s, CELL(REGION_PSEUDO, i)); }
static void psw(TexState *s, uint32_t i, Value v) { cell_set(s, CELL(REGION_PSEUDO, i), v, true); }
static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }

static const char STACK0[] = "0 g 0 G";

static void push_item(TexState *s, PdfItem *item);

long pdf_cstack_total(TexState *s) { return (long)psv(s, PS_CSTACK_COUNT) + 1; }

/* The initial node of stack n (stack 0 is made when it is first needed: page-wise, direct, "0 g 0 G"). */
static uint32_t cs_base(TexState *s, long n) {
    uint32_t id = (uint32_t)psv(s, PS_CSTACK_BASE + 2 * (uint32_t)n);
    if (id == 0 && n == 0) {
        id = ident_intern(s, 0, HK_CSTACK_, CSF_PAGE | (2 << 1), (const uint8_t *)STACK0, strlen(STACK0));
        psw(s, PS_CSTACK_BASE, id);
        psw(s, PS_CSTACK_BASE + 1, id);
    }
    return id;
}

static uint32_t cs_current(TexState *s, long n) {
    uint32_t id = (uint32_t)psv(s, PS_CSTACK_BASE + 2 * (uint32_t)n + 1);
    return id ? id : cs_base(s, n);
}

static void text_of(TexState *s, TokList *l, StrBuf *out) {
    StrBuf *saved = s->capture;
    s->capture = out;
    token_show(s, l);
    s->capture = saved;
}

long pdf_colorstack_init(TexState *s) {
    bool page = scan_keyword(s, "page");
    int mode = 0;
    if (scan_keyword(s, "direct")) mode = 2;
    else if (scan_keyword(s, "page")) mode = 1;
    else (void)scan_keyword(s, "origin");
    TokList *l = scan_toks(s, false, true);
    StrBuf *text = sb_new(s);
    text_of(s, l, text);
    toklist_release(l);
    long n = (long)psv(s, PS_CSTACK_COUNT) + 1;
    (void)cs_base(s, 0);
    uint32_t id = ident_intern(s, 0, HK_CSTACK_, (page ? CSF_PAGE : 0) | (mode << 1), text->data, text->length);
    sb_free(s, text);
    psw(s, PS_CSTACK_COUNT, n);
    psw(s, PS_CSTACK_BASE + 2 * (uint32_t)n, id);
    psw(s, PS_CSTACK_BASE + 2 * (uint32_t)n + 1, id);
    return n;
}

/* The whatsit for an action on a stack; it takes the reference to `toks` (NULL for pop and current). */
static Node *colorstack_node(TexState *s, long n, int action, TokList *toks) {
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_COLORSTACK;
    w->a = (int32_t)n;
    w->b = action;
    w->toks = toks;
    return w;
}

void pdf_colorstack_scan(TexState *s) {
    if ((long)cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0) {
        pdf_fatal_error(s, "\\pdfcolorstack", "not allowed in DVI mode (\\pdfoutput <= 0)");
    }
    long stack = scan_int(s);
    (void)cs_base(s, 0);
    if (stack < 0 || stack >= pdf_cstack_total(s)) {
        if (stack < 0) {
            print_err(s, "Invalid negative color stack number");
        } else {
            print_err(s, "Unknown color stack number ");
            print_int(s, stack);
        }
        error_end(s);
        stack = 0;
    }
    int action;
    if (scan_keyword(s, "set")) {
        action = CSA_SET;
    } else if (scan_keyword(s, "push")) {
        action = CSA_PUSH;
    } else if (scan_keyword(s, "pop")) {
        action = CSA_POP;
    } else if (scan_keyword(s, "current")) {
        action = CSA_CURRENT;
    } else {
        print_err(s, "Color stack action is missing");
        error_end(s);
        return;
    }
    TokList *text = NULL;
    if (action == CSA_SET || action == CSA_PUSH) {
        text = scan_toks(s, false, true);
    }
    tail_append(s, colorstack_node(s, stack, action, text));
}

Node *pdf_colorstack_push_node(TexState *s, long stack, TokList *colour) {
    return colorstack_node(s, stack, CSA_PUSH, colour);
}

Node *pdf_colorstack_pop_node(TexState *s, long stack) {
    return colorstack_node(s, stack, CSA_POP, NULL);
}

/* An action on stack n at shipout: `colour` (of `length` bytes) is the colour of set and push. Returns true with the literal to write
 * in `text` and its mode (0 origin, 1 page, 2 direct). */
static bool cstack_act(TexState *s, long n, int action, const uint8_t *colour, size_t length, StrBuf *text, int *mode) {
    uint32_t base = cs_base(s, n);
    uint32_t cur = cs_current(s, n);
    const HyphNode *b = ident_node(s, base);
    *mode = (b->lang >> 1) & 3;
    uint32_t now = cur;
    switch (action) {
    case CSA_SET:
    case CSA_PUSH: {
        uint32_t parent = cur;
        if (action == CSA_SET) {
            parent = ident_node(s, cur)->parent;
        }
        now = ident_intern(s, parent, HK_CSTACK_, b->lang, colour, length);
        break;
    }
    case CSA_POP: {
        uint32_t parent = ident_node(s, cur)->parent;
        if (parent == 0) {
            char msg[64];
            snprintf(msg, sizeof msg, "pop empty color page stack %ld", n);
            pdf_warn(s, true, NULL, msg, NULL, "");
            return false;
        }
        now = parent;
        break;
    }
    case CSA_CURRENT:
        break;
    }
    psw(s, PS_CSTACK_BASE + 2 * (uint32_t)n + 1, now);
    const HyphNode *c = ident_node(s, now);
    for (uint32_t i = 0; i < c->length; ++i) {
        strbuf_append(text, c->data[i]);
    }
    return true;
}

/* The whatsit at shipout. Returns true with the literal to write in `text` and its mode (0 origin, 1 page, 2 direct). */
bool pdf_cstack_ship(TexState *s, const Node *w, StrBuf *text, int *mode) {
    StrBuf *t = sb_new(s);
    if (w->b == CSA_SET || w->b == CSA_PUSH) {
        text_of(s, w->toks, t);
    }
    bool written = cstack_act(s, w->a, w->b, t->data, t->length, text, mode);
    sb_free(s, t);
    return written;
}

/* A color special of a Unicode document (xdvipdfmx's colour stack is stack 0): as pdf_cstack_ship. */
bool pdf_cstack_special(TexState *s, int action, const uint8_t *colour, size_t length, StrBuf *text, int *mode) {
    return cstack_act(s, 0, action, colour, length, text, mode);
}

/* An outline of xdvipdfmx's pdf:outline: its level, whether it is closed, its title (the bytes the string stands for) and its action
 * (a dictionary, written as a user action of \pdfoutline is). pdfTeX's numbers are taken as \pdfoutline takes them. */
void pdf_dvipdfmx_outline(TexState *s, long level, bool closed, const uint8_t *title, size_t title_len, const uint8_t *action,
                          size_t action_len) {
    pdf_check_version(s);
    pdf_objects_add(s, 3, 2 * pdf_streamed(s, 1));
    PdfItem *item = pdf_item_new(PI_OUTLINE);
    item->num = level;
    /* the title as the writer puts it between parentheses: with the parentheses, the backslash and the bytes that are not printable
     * ASCII escaped */
    StrBuf *escaped = sb_new(s);
    for (size_t i = 0; i < title_len; ++i) {
        uint8_t c = title[i];
        if (c == '(' || c == ')' || c == '\\') {
            strbuf_append(escaped, '\\');
            strbuf_append(escaped, c);
        } else if (c < 32 || c > 126) {
            char octal[8];
            snprintf(octal, sizeof octal, "\\%03o", (unsigned)c);
            strbuf_append_text(escaped, octal);
        } else {
            strbuf_append(escaped, c);
        }
    }
    StrBuf *act = sb_new(s);                                       /* name SOH attr SOH action */
    strbuf_append(act, 1);
    strbuf_append(act, 1);
    strbuf_append_bytes(act, action, action_len);
    item->attr_off = pdf_item_text(item, escaped->data, escaped->length);
    item->attr_len = (uint32_t)escaped->length;
    item->res_off = pdf_item_text(item, act->data, act->length);
    item->res_len = (uint32_t)act->length;
    uint32_t flags = OUTLINE_LEVEL;
    if (action_len > 0) {
        flags |= 1u | 2u;
    }
    if (closed) {
        flags |= OUTLINE_CLOSED;
    }
    item->flags = flags;
    sb_free(s, act);
    sb_free(s, escaped);
    push_item(s, item);
}

/* The entries of xdvipdfmx's pdf:docinfo (PI_INFO) or pdf:docview and pdf:put @catalog (PI_CATALOG), as \pdfinfo and \pdfcatalog
 * keep their text. */
void pdf_dvipdfmx_text_item(TexState *s, int kind, const uint8_t *text, size_t length) {
    PdfItem *item = pdf_item_new(kind);
    pdf_item_text(item, text, length);
    push_item(s, item);
}

/* What stack n writes when a page begins: its current colour, unless it is the default black. */
bool pdf_cstack_page_start(TexState *s, long n, StrBuf *text, int *mode) {
    uint32_t base = cs_base(s, n);
    const HyphNode *b = ident_node(s, base);
    if (!(b->lang & CSF_PAGE)) return false;
    const HyphNode *c = ident_node(s, cs_current(s, n));
    if (c->length == strlen(STACK0) && memcmp(c->data, STACK0, c->length) == 0) return false;
    *mode = (b->lang >> 1) & 3;
    for (uint32_t i = 0; i < c->length; ++i) strbuf_append(text, c->data[i]);
    return true;
}

/* ---- object numbers ----
 * pdfTeX numbers the objects it writes from one counter, and TeX sees the numbers: \pdflastobj, \pdflastxform, \pdflastximage,
 * \pdflastannot, \pdflastlink, \pdfpageref and the `id=` of an image in the log. pdfTeX takes numbers while it reads the document
 * (\pdfobj, \pdfxform, \pdfximage, \pdfannot, \pdfstartlink, \pdfoutline, the open action of \pdfcatalog) and while it ships a page
 * (its resources, dictionary, contents and page-tree node, a font's first use, the pieces of a link that continues it, a destination,
 * the objects an image or a form takes when it is written). With \pdfobjcompresslevel above 0 (PDF 1.5) it also puts the
 * dictionaries of level 1 or 2 into object streams, and takes the number of a new /ObjStm when the first object of every hundred is
 * begun. So the counter is A + ceil(C / 100): A (PS_OBJPTR) the numbers taken but those of the object streams, C (PS_OBJSTM_OBJS)
 * the objects put into object streams.
 *
 * Every number TeX sees is pdfTeX's, and the writer (pdfout.c) uses it for the object TeX sees it as; what TeX never sees (a page,
 * a font, a link's continuation, an image's mask) is numbered by the writer after the last number pdfTeX would have taken. A and C
 * are relative cells (cell_relative): what a page takes is added without a read (pdf_objects_add), so a page that takes another
 * number makes the units that read the counter run again (they give TeX another number) and no other: the pages after it are
 * replayed with the counter moved (record.c, rec_fold). A unit that hands out a number reads both (pdf_allocate_object_number).
 * A number is reserved for page n and for a numbered destination the first time it is asked for: the PSEUDO cells PS_PAGEOBJ_BASE + n
 * and PS_DESTOBJ_BASE + id + 65536; PS_PAGEDONE_BASE + n says that page n has a number, reserved or taken when it was shipped. */
/* A read of A or C. The piece may have added to the cell already without reading it (pdf_objects_add): then the value depends on the
 * one the cell had before the piece, and rec_read_written notes that read, which psv would not (the cell is marked as read since). */
static long counter_read(TexState *s, int which) {
    rec_read_written(s, CELL(REGION_PSEUDO, which));
    return (long)psv(s, which);
}

static long objects_now(TexState *s) {
    long taken = counter_read(s, PS_OBJPTR);
    long streamed = counter_read(s, PS_OBJSTM_OBJS);
    return taken + (streamed + 99) / 100;
}

long pdf_allocate_object_number(TexState *s) {
    long n = objects_now(s) + 1;
    long taken = counter_read(s, PS_OBJPTR);
    psw(s, PS_OBJPTR, (Value)(taken + 1));
    return n;
}

/* The highest number pdfTeX would have handed out so far (the writer's own objects come after it), without a read. */
long pdf_objects_peek(const TexState *s) {
    long taken = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_OBJPTR));
    long streamed = (long)cell_peek(s, CELL(REGION_PSEUDO, PS_OBJSTM_OBJS));
    return taken + (streamed + 99) / 100;
}

void pdf_objects_add(TexState *s, long numbers, long streamed) {
    if (numbers > 0) {
        Cell cell = CELL(REGION_PSEUDO, PS_OBJPTR);
        cell_set(s, cell, cell_peek(s, cell) + numbers, true);
        s->objects_added += numbers;
    }
    if (streamed > 0) {
        Cell cell = CELL(REGION_PSEUDO, PS_OBJSTM_OBJS);
        cell_set(s, cell, cell_peek(s, cell) + streamed, true);
        s->streamed_added += streamed;
    }
}

/* pdfTeX's check_pdfversion, before anything is written: the first time, \pdfminorversion and \pdfobjcompresslevel are fixed (object
 * streams need PDF 1.5); afterwards \pdfminorversion may not change. */
void pdf_check_version(TexState *s) {
    long minor = int_par(s, INT_PDFMINORVERSION);
    Value fixed = psv(s, PS_PDF_MINOR);
    if (fixed != 0) {
        if ((long)fixed - 1 != minor) {
            pdf_fatal_error(s, "setup", "PDF version cannot be changed after data is written to the PDF file");
        }
        return;
    }
    psw(s, PS_PDF_MINOR, (Value)minor + 1);
    long level = int_par(s, INT_PDFOBJCOMPRESSLEVEL);
    if (level < 0) {
        level = 0;
    }
    if (level > 3) {
        level = 3;
    }
    if (minor < 5 && level > 0) {
        print_ln(s);
        print_str(s, "pdfTeX warning (Object streams): \\pdfobjcompresslevel > 0 requires PDF-1.5 or greater. Object streams disabled now.");
        print_ln(s);
        history_at_least(s, HISTORY_WARNING);
        level = 0;
    }
    psw(s, PS_OBJCOMPRESS, (Value)level + 1);
}

/* Whether pdfTeX puts an object of compression level `level` (1: a dictionary of the document, 2: one copied from a PDF image, 0: a
 * stream) into an object stream: 1 or 0, as a count. */
long pdf_streamed(TexState *s, int level) {
    Value fixed = psv(s, PS_OBJCOMPRESS);
    if (fixed == 0) {
        tex_fatal(s, "This can't happen (an object written before the version is fixed)");
    }
    if (level > 0 && (long)fixed - 1 >= (long)level) {
        return 1;
    }
    return 0;
}

/* An object pdfTeX writes now under a number taken before: counted if it goes into an object stream. */
void pdf_object_written(TexState *s, int level) {
    pdf_objects_add(s, 0, pdf_streamed(s, level));
}

long pdf_page_objnum(TexState *s, long page) {
    if (page < 1 || page > 65535) pdf_fatal_error(s, "ext1", "page number out of range for a page reference");
    uint32_t cell = PS_PAGEOBJ_BASE + (uint32_t)page;
    long n = (long)psv(s, cell);
    if (!n) {
        /* (a page shipped before its first reference took a number that only the writer knows: it is given this one instead, which
         * pdfTeX does not take, DEVIATIONS.md) */
        n = pdf_allocate_object_number(s);
        psw(s, cell, n);
        psw(s, PS_PAGEDONE_BASE + (uint32_t)page, 1);
    }
    return n;
}

/* Page n is being shipped: pdfTeX takes its number unless it was reserved. */
void pdf_page_shipped(TexState *s, long page) {
    if (page < 1 || page > 65535) {
        pdf_objects_add(s, 1, 0);            /* (pages past 65535 cannot be referred to: each takes its number) */
        return;
    }
    uint32_t cell = PS_PAGEDONE_BASE + (uint32_t)page;
    if (psv(s, cell) != 0) {
        return;
    }
    psw(s, cell, 1);
    pdf_objects_add(s, 1, 0);
}

/* Whether the identifier of a destination (kind 0) had an object number, giving it one (pdfTeX's get_obj takes one the first time a
 * link, an outline or the catalog refers to the destination, or it is shipped): true when it had none. The same for the font
 * descriptor (kind 2) of a font replaced in an included PDF (pdf_image_written). One chain of the identity table per bucket of the
 * key's hash, as destination_claim. */
static bool destination_numbered(TexState *s, int kind, const uint8_t *key, size_t length) {
    uint64_t hash = 1469598103934665603ull;
    hash = (hash ^ (uint64_t)(uint32_t)kind) * 1099511628211ull;
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ key[i]) * 1099511628211ull;
    }
    uint32_t bucket_cell = PS_DESTNUM_BASE + (uint32_t)(hash % PS_DESTSEEN_BUCKETS);
    uint32_t root = (uint32_t)psv(s, bucket_cell);
    for (uint32_t id = root; id != 0;) {
        const HyphNode *entry = ident_node(s, id);
        if (entry->lang == kind && entry->length == length && memcmp(entry->data, key, length) == 0) {
            return false;
        }
        id = entry->parent;
    }
    uint32_t next = ident_intern(s, root, HK_DEST_SEEN_, kind, key, length);
    psw(s, bucket_cell, next);
    return true;
}

/* A destination name a link, an outline, the catalog or a shipped destination refers to: pdfTeX takes its number the first time. */
void pdf_destination_name_used(TexState *s, const uint8_t *name, size_t length) {
    if (destination_numbered(s, 0, name, length)) {
        pdf_objects_add(s, 1, 0);
    }
}

/* What a reference to a form or an image takes from it: the kind, width, height and depth, and for a page of a PDF the size of its box
 * (thousandths of a bp, 0 for any other image). They are cells written where the object is made, so that a unit that refers to it
 * reads them and runs again when they change (the list of shipped items is not a cell). Three cells per number:
 *   3n      (kind << 32) | width, kind 1 a form, 2 an image (0: no such object), and for an image its pdfTeX colour (IMAGE_PROCSET_*,
 *           times 256) and the kind of its group (IMAGE_GROUP_*, times 4096) in the bits above the kind
 *   3n + 1  (height << 32) | depth
 *   3n + 2  (box width << 32) | box height */
enum { XOBJ_FORM = 1, XOBJ_IMAGE = 2, XOBJ_NUM_LIMIT = 0x100000 };
/* For the number of a \pdfobj object, the third cell: whether pdfTeX has written it (object_state_get) */
typedef enum { OBJECT_NONE = 0, OBJECT_PENDING = 1, OBJECT_STREAM_PENDING = 2, OBJECT_WRITTEN = 3 } ObjectState;

static Value pack32(int32_t high, int32_t low) {
    uint64_t bits = ((uint64_t)(uint32_t)high << 32) | (uint64_t)(uint32_t)low;
    return (Value)bits;
}

static int32_t unpack_high(Value v) {
    return (int32_t)(uint32_t)((uint64_t)v >> 32);
}

static int32_t unpack_low(Value v) {
    return (int32_t)(uint32_t)(uint64_t)v;
}

static void xobject_dims_write(TexState *s, long num, int kind, int image_flags, int32_t w, int32_t h, int32_t d, int32_t box_w,
                               int32_t box_h) {
    if (num < 0 || num >= XOBJ_NUM_LIMIT) {
        if (kind == XOBJ_FORM) {
            pdf_fatal_error(s, "ext1", "form object number out of range");
        } else {
            pdf_fatal_error(s, "ext1", "image object number out of range");
        }
    }
    uint32_t at = PS_XOBJDIM_BASE + 3 * (uint32_t)num;
    psw(s, at, pack32(kind | image_flags << 8, w));
    psw(s, at + 1, pack32(h, d));
    psw(s, at + 2, pack32(box_w, box_h));
}

/* The dimensions of form or image num (kind XOBJ_FORM or XOBJ_IMAGE), read from its cells; false when there is no such object. */
static bool xobject_dims_read(TexState *s, long num, int kind, int32_t *w, int32_t *h, int32_t *d) {
    if (num < 0 || num >= XOBJ_NUM_LIMIT) {
        return false;
    }
    uint32_t at = PS_XOBJDIM_BASE + 3 * (uint32_t)num;
    Value first = psv(s, at);
    if ((unpack_high(first) & 0xff) != kind) {
        return false;
    }
    Value second = psv(s, at + 1);
    *w = unpack_low(first);
    *h = unpack_high(second);
    *d = unpack_low(second);
    return true;
}

int pdf_ximage_flags(TexState *s, long num) {
    if (num < 0 || num >= XOBJ_NUM_LIMIT) {
        return 0;
    }
    uint32_t at = PS_XOBJDIM_BASE + 3 * (uint32_t)num;
    int32_t high = unpack_high(psv(s, at));
    if ((high & 0xff) != XOBJ_IMAGE) {
        return 0;
    }
    return (high >> 8) & 0xff;
}

/* Whether a \pdfobj object is written yet: the third cell of its number (one an image or a form does not use: their numbers are
 * not those of objects). A number past XOBJ_NUM_LIMIT has none: such an object is not counted when it is written. */
static ObjectState object_state_get(TexState *s, long n) {
    if (n <= 0 || n >= XOBJ_NUM_LIMIT) {
        return OBJECT_NONE;
    }
    Value v = psv(s, PS_XOBJDIM_BASE + 3 * (uint32_t)n + 2);
    switch (v) {
    case OBJECT_PENDING:
        return OBJECT_PENDING;
    case OBJECT_STREAM_PENDING:
        return OBJECT_STREAM_PENDING;
    case OBJECT_WRITTEN:
        return OBJECT_WRITTEN;
    default:
        return OBJECT_NONE;            /* (the box of an image, or nothing) */
    }
}

static void object_state_set(TexState *s, long n, ObjectState state) {
    if (n <= 0 || n >= XOBJ_NUM_LIMIT) {
        return;
    }
    if (unpack_high(psv(s, PS_XOBJDIM_BASE + 3 * (uint32_t)n)) != 0) {
        return;                         /* (the number of a form or an image: useobjnum gave it again) */
    }
    psw(s, PS_XOBJDIM_BASE + 3 * (uint32_t)n + 2, (Value)state);
}

/* What pdfTeX's writing of image n takes of the object numbers, written by \pdfximage (image_profile_write): an identity entry in
 * PS_FORMTEXT_BASE + n (a number of an image is not one of a form). Seven 32-bit words: the numbers its writing takes but those of
 * the objects copied from a PDF and of new font descriptors, of them the dictionaries of level 2 and of level 1, the flags
 * IMAGE_PROFILE_*, the number in the file of a PDF page's /Group that is a reference (0: none), the count of the objects copied from
 * the PDF (Image.pdf_objects) and the length of the file's name. Then the copied objects, a word each, the file's name, and the font
 * descriptors of its replaced fonts, "file slant extend" a line each, in the order of the copied fonts. */
enum { IMAGE_PROFILE_GROUP_REF = 1, IMAGE_PROFILE_PNG_GROUP = 2 };
enum { IMAGE_PROFILE_WORDS = 7 };

static void put_word(uint8_t *at, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        at[i] = (uint8_t)(value >> (8 * i));
    }
}

static uint32_t get_word(const uint8_t *at) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= (uint32_t)at[i] << (8 * i);
    }
    return value;
}

static void image_profile_write(TexState *s, long num, const Image *img, const char *path) {
    if (num <= 0 || num >= (long)PS_FORM_LIMIT) {
        pdf_fatal_error(s, "ext1", "image object number out of range");
    }
    if (img->write_numbers > (long)UINT32_MAX || img->write_level2 > (long)UINT32_MAX || img->write_level1 > (long)UINT32_MAX ||
        img->npdf_objects > (size_t)PDFDOC_OBJECTS_MAX) {
        pdf_fatal_error(s, "ext1", "an image with too many objects to copy");
    }
    if (img->group_obj < 0 || img->group_obj >= (1l << 30)) {
        pdf_fatal_error(s, "ext1", "an image whose group has an object number out of range");
    }
    uint32_t flags = 0;
    if (img->kind == IMG_PDF && img->group == IMAGE_GROUP_PDF && img->group_ref) {
        flags |= IMAGE_PROFILE_GROUP_REF;
    }
    if (img->kind == IMG_PNG && img->png_needs_group) {
        flags |= IMAGE_PROFILE_PNG_GROUP;
    }
    size_t path_length = 0;
    if (img->kind == IMG_PDF) {
        path_length = strlen(path);
    }
    if (path_length > 65535) {
        pdf_fatal_error(s, "ext1", "an image file name longer than 65535 characters");
    }
    size_t length = 4 * IMAGE_PROFILE_WORDS + 4 * img->npdf_objects + path_length + img->font_keys.length;
    uint8_t *data = xmalloc(length + 1);
    put_word(data, (uint32_t)img->write_numbers);
    put_word(data + 4, (uint32_t)img->write_level2);
    put_word(data + 8, (uint32_t)img->write_level1);
    put_word(data + 12, flags);
    put_word(data + 16, (uint32_t)img->group_obj);
    put_word(data + 20, (uint32_t)img->npdf_objects);
    put_word(data + 24, (uint32_t)path_length);
    size_t at = 4 * IMAGE_PROFILE_WORDS;
    for (size_t i = 0; i < img->npdf_objects; ++i) {
        put_word(data + at, img->pdf_objects[i]);
        at += 4;
    }
    if (path_length > 0) {
        memcpy(data + at, path, path_length);
        at += path_length;
    }
    if (img->font_keys.length > 0) {
        memcpy(data + at, img->font_keys.data, img->font_keys.length);
    }
    uint32_t id = ident_intern(s, 0, HK_LINK_, 3, data, length);
    free(data);
    psw(s, PS_FORMTEXT_BASE + (uint32_t)num, id);
}

/* ---- named objects of xdvipdfmx ----
 * A Unicode document names PDF objects in its specials (pdf:obj @name, pdf:stream @name, pdf:bxobj @name) and refers to them as
 * @name, in any special, before they are made too. xdvipdfmx keeps the objects by name for the whole document and writes each at the
 * end, with what pdf:put added to it. Here a name's state is an entry of the identity table, the newest first in the chain of the cell
 * PS_DVNAMED_BASE + bucket (a hash of the name): the kind (the entry's flags, DVN_*), then the length of the name (a word), the name,
 * the object number (a word), the length of the first text (a word), the first text and the second text. An object or a stream is
 * written as an item each time its state changes, so that the writer writes the last one (its last definition); a name referred to
 * before it is made is written as null, unless it becomes a form or an image under its number. */
static uint32_t dvnamed_bucket(const uint8_t *name, size_t length) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ name[i]) * 1099511628211ull;
    }
    return PS_DVNAMED_BASE + (uint32_t)(hash % PS_DVNAMED_BUCKETS);
}

/* The entry of `name` in a chain (0: none). */
static uint32_t dvnamed_find(TexState *s, uint32_t root, const uint8_t *name, size_t length) {
    for (uint32_t id = root; id != 0;) {
        const HyphNode *entry = ident_node(s, id);
        if (entry->length < 4) {
            tex_fatal(s, "This can't happen (a named object of xdvipdfmx)");
        }
        uint32_t name_length = get_word(entry->data);
        if (name_length == length && entry->length >= 4 + (size_t)name_length && memcmp(entry->data + 4, name, length) == 0) {
            return id;
        }
        id = entry->parent;
    }
    return 0;
}

void pdf_dvnamed_get(TexState *s, const uint8_t *name, size_t length, DvNamed *out) {
    memset(out, 0, sizeof *out);
    out->kind = DVN_NONE;
    uint32_t root = (uint32_t)psv(s, dvnamed_bucket(name, length));
    uint32_t id = dvnamed_find(s, root, name, length);
    if (id == 0) {
        return;
    }
    const HyphNode *entry = ident_node(s, id);
    size_t at = 4 + length;
    if (entry->length < at + 8) {
        tex_fatal(s, "This can't happen (a named object of xdvipdfmx)");
    }
    out->kind = entry->lang;
    out->num = (long)get_word(entry->data + at);
    size_t first = get_word(entry->data + at + 4);
    at += 8;
    if (entry->length - at < first) {
        tex_fatal(s, "This can't happen (a named object of xdvipdfmx)");
    }
    out->text = entry->data + at;
    out->length = first;
    out->text2 = entry->data + at + first;
    out->length2 = entry->length - at - first;
}

/* The state of a name becomes (kind, num, text, text2). */
static void dvnamed_store(TexState *s, const uint8_t *name, size_t length, int kind, long num, const uint8_t *text, size_t text_length,
                          const uint8_t *text2, size_t text2_length) {
    if (length > UINT32_MAX / 4 || text_length > UINT32_MAX / 4 || text2_length > UINT32_MAX / 4 || num <= 0 ||
        num > (long)(UINT32_MAX / 2)) {
        tex_fatal(s, "This can't happen (a named object of xdvipdfmx too large)");
    }
    size_t size = 4 + length + 8 + text_length + text2_length;
    uint8_t *data = xmalloc(size);
    put_word(data, (uint32_t)length);
    memcpy(data + 4, name, length);
    put_word(data + 4 + length, (uint32_t)num);
    put_word(data + 4 + length + 4, (uint32_t)text_length);
    if (text_length > 0) {
        memcpy(data + 4 + length + 8, text, text_length);
    }
    if (text2_length > 0) {
        memcpy(data + 4 + length + 8 + text_length, text2, text2_length);
    }
    uint32_t cell = dvnamed_bucket(name, length);
    uint32_t root = (uint32_t)psv(s, cell);
    uint32_t id = ident_intern(s, root, HK_DVNAMED_, kind, data, size);
    free(data);
    psw(s, cell, id);
}

long pdf_dvnamed_reference(TexState *s, const uint8_t *name, size_t length) {
    DvNamed now;
    pdf_dvnamed_get(s, name, length, &now);
    if (now.kind != DVN_NONE) {
        return now.num;
    }
    long num = pdf_allocate_object_number(s);
    dvnamed_store(s, name, length, DVN_RESERVED, num, NULL, 0, NULL, 0);
    PdfItem *item = pdf_item_new(PI_OBJ);
    item->num = num;
    item->flags = OBJF_IMMEDIATE | OBJF_DVNULL;
    item->res_off = pdf_item_text(item, (const uint8_t *)"null", 4);
    item->res_len = 4;
    push_item(s, item);
    return num;
}

long pdf_dvnamed_number(TexState *s, const uint8_t *name, size_t length) {
    DvNamed now;
    pdf_dvnamed_get(s, name, length, &now);
    if (now.kind == DVN_NONE) {
        return pdf_allocate_object_number(s);
    }
    return now.num;
}

void pdf_dvnamed_set(TexState *s, const uint8_t *name, size_t length, int kind, long num, const uint8_t *text, size_t text_length,
                     const uint8_t *text2, size_t text2_length) {
    DvNamed now;
    pdf_dvnamed_get(s, name, length, &now);
    bool same = now.kind == kind && now.num == num && now.length == text_length && now.length2 == text2_length;
    if (same && text_length > 0 && memcmp(now.text, text, text_length) != 0) {
        same = false;
    }
    if (same && text2_length > 0 && memcmp(now.text2, text2, text2_length) != 0) {
        same = false;
    }
    if (same) {
        return;                                 /* (as it was: no new definition) */
    }
    dvnamed_store(s, name, length, kind, num, text, text_length, text2, text2_length);
    switch (kind) {
    case DVN_OBJECT: {
        PdfItem *item = pdf_item_new(PI_OBJ);
        item->num = num;
        item->flags = OBJF_IMMEDIATE;
        item->res_off = pdf_item_text(item, text, text_length);
        item->res_len = (uint32_t)text_length;
        push_item(s, item);
        break;
    }
    case DVN_STREAM: {
        /* text: the entries of the stream's dictionary; text2: its data, deflated as the document's other streams */
        PdfItem *item = pdf_item_new(PI_OBJ);
        item->num = num;
        item->flags = OBJF_IMMEDIATE | OBJF_STREAM;
        item->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
        if (text_length > 0) {
            item->attr_off = pdf_item_text(item, text, text_length);
            item->attr_len = (uint32_t)text_length;
        }
        item->res_off = pdf_item_text(item, text2, text2_length);
        item->res_len = (uint32_t)text2_length;
        push_item(s, item);
        break;
    }
    case DVN_NONE:
    case DVN_RESERVED:
    case DVN_FORM:
    case DVN_IMAGE:
        break;                                  /* (a form is written by its item, an image by its own) */
    }
}

/* ---- files of PDF images ----
 * pdfTeX keeps a PDF file open while an image of it is read and not yet written (pdftoepdf.cc, find_add_document and epdf_delete:
 * `occurences`), and while it is open it copies each object of the file once: an image of the file written after another copies only
 * the objects that one did not. A record per file says how many of its images are read and not written and which of its objects have
 * been copied since it was opened: the cell PS_PDFDOC_BASE + bucket (by a hash of the file's name) holds an identity entry with the
 * records of the files of that bucket, each the length of the name (a word), the name, the count, the number of objects copied and
 * their numbers in increasing order (a word each). */
typedef struct {
    uint32_t live;              /* images of the file read and not written */
    uint32_t *copied;           /* the objects copied since the file was opened, in increasing order */
    size_t ncopied;
} PdfDoc;

static uint32_t pdfdoc_bucket(const char *path, size_t length) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ (uint8_t)path[i]) * 1099511628211ull;
    }
    return PS_PDFDOC_BASE + (uint32_t)(hash % PS_PDFDOC_BUCKETS);
}

/* The record of the file `path` in a bucket's entry `data` (`length` bytes): its offset and length (false: none). */
static bool pdfdoc_find(TexState *s, const uint8_t *data, size_t length, const char *path, size_t path_length, size_t *found_at,
                        size_t *found_length) {
    size_t at = 0;
    while (at < length) {
        if (length - at < 4) {
            tex_fatal(s, "This can't happen (a record of a PDF file)");
        }
        size_t name_length = get_word(data + at);
        if (length - at - 4 < name_length + 8) {
            tex_fatal(s, "This can't happen (a record of a PDF file)");
        }
        size_t count = get_word(data + at + 4 + name_length + 4);
        size_t record = 4 + name_length + 8;
        if ((length - at - record) / 4 < count) {
            tex_fatal(s, "This can't happen (a record of a PDF file)");
        }
        record += 4 * count;
        if (name_length == path_length && memcmp(data + at + 4, path, path_length) == 0) {
            *found_at = at;
            *found_length = record;
            return true;
        }
        at += record;
    }
    return false;
}

static void pdfdoc_load(TexState *s, const char *path, PdfDoc *doc) {
    size_t path_length = strlen(path);
    doc->live = 0;
    doc->copied = NULL;
    doc->ncopied = 0;
    uint32_t id = (uint32_t)psv(s, pdfdoc_bucket(path, path_length));
    if (id == 0) {
        return;
    }
    const HyphNode *entry = ident_node(s, id);
    size_t at = 0;
    size_t record = 0;
    if (!pdfdoc_find(s, entry->data, entry->length, path, path_length, &at, &record)) {
        return;
    }
    const uint8_t *p = entry->data + at + 4 + path_length;
    doc->live = get_word(p);
    doc->ncopied = get_word(p + 4);
    if (doc->ncopied > 0) {
        doc->copied = xmalloc(doc->ncopied * sizeof *doc->copied);
        for (size_t i = 0; i < doc->ncopied; ++i) {
            doc->copied[i] = get_word(p + 8 + 4 * i);
        }
    }
}

/* Writes the record of `path` (none when no image of the file is open), and frees doc's list. */
static void pdfdoc_store(TexState *s, const char *path, PdfDoc *doc) {
    size_t path_length = strlen(path);
    uint32_t cell = pdfdoc_bucket(path, path_length);
    uint32_t id = (uint32_t)psv(s, cell);
    const uint8_t *old = NULL;
    size_t old_length = 0;
    size_t at = 0;
    size_t record = 0;
    if (id != 0) {
        const HyphNode *entry = ident_node(s, id);
        old = entry->data;
        old_length = entry->length;
        if (!pdfdoc_find(s, old, old_length, path, path_length, &at, &record)) {
            at = old_length;
            record = 0;
        }
    }
    size_t mine = 0;
    if (doc->live > 0) {
        mine = 4 + path_length + 8 + 4 * doc->ncopied;
    }
    size_t length = old_length - record + mine;
    uint8_t *data = xmalloc(length + 1);
    if (at > 0) {
        memcpy(data, old, at);
    }
    if (old_length > at + record) {
        memcpy(data + at, old + at + record, old_length - at - record);
    }
    if (mine > 0) {
        uint8_t *p = data + old_length - record;
        put_word(p, (uint32_t)path_length);
        memcpy(p + 4, path, path_length);
        put_word(p + 4 + path_length, doc->live);
        put_word(p + 8 + path_length, (uint32_t)doc->ncopied);
        for (size_t i = 0; i < doc->ncopied; ++i) {
            put_word(p + 12 + path_length + 4 * i, doc->copied[i]);
        }
    }
    uint32_t next = 0;
    if (length > 0) {
        next = ident_intern(s, 0, HK_LINK_, 4, data, length);
    }
    free(data);
    free(doc->copied);
    doc->copied = NULL;
    doc->ncopied = 0;
    if (next != id) {
        psw(s, cell, next);
    }
}

/* An image of the PDF file `path` is read: the file is open until it is written. */
static void pdfdoc_read(TexState *s, const char *path) {
    PdfDoc doc;
    pdfdoc_load(s, path, &doc);
    if (doc.live >= UINT32_MAX - 1) {
        free(doc.copied);
        pdf_fatal_error(s, "ext1", "too many images of one PDF file");
    }
    doc.live += 1;
    pdfdoc_store(s, path, &doc);
}

static bool copied_has(const uint32_t *list, size_t n, uint32_t number) {
    size_t low = 0;
    size_t high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (list[mid] == number) {
            return true;
        }
        if (list[mid] < number) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return false;
}

static int compare_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    if (x < y) {
        return -1;
    }
    if (x > y) {
        return 1;
    }
    return 0;
}

/* The next line of the font keys from `*at` (its length; *at moves past it), or false at their end. */
static bool next_font_key(const uint8_t *keys, size_t length, size_t *at, size_t *line) {
    if (*at >= length) {
        return false;
    }
    const uint8_t *eol = memchr(keys + *at, '\n', length - *at);
    size_t n = length - *at;
    if (eol != NULL) {
        n = (size_t)(eol - (keys + *at));
    }
    *line = n;
    return true;
}

/* Image n is written (the first page or form that shows it is shipped, or \immediate\pdfximage): what that takes of the object
 * numbers. `group` says how a PDF page's /Group is written: IMAGE_WRITE_GROUP_OBJECT as an object of its own (the page or form has a
 * group), IMAGE_WRITE_GROUP_INLINE copied into the form, IMAGE_WRITE_NO_GROUP for an image without one. */
void pdf_image_written(TexState *s, long image, ImageWriteGroup group) {
    if (image <= 0 || image >= (long)PS_FORM_LIMIT) {
        pdf_fatal_error(s, "ext1", "image object number out of range");
    }
    uint32_t id = (uint32_t)psv(s, PS_FORMTEXT_BASE + (uint32_t)image);
    if (id == 0) {
        tex_fatal(s, "This can't happen (an image without its profile)");
    }
    const HyphNode *entry = ident_node(s, id);
    size_t length = entry->length;
    if (length < 4 * IMAGE_PROFILE_WORDS) {
        tex_fatal(s, "This can't happen (an image's profile)");
    }
    uint8_t *copy = xmalloc(length + 1);
    memcpy(copy, entry->data, length);
    long numbers = (long)get_word(copy);
    long level2 = (long)get_word(copy + 4);
    long level1 = (long)get_word(copy + 8);
    uint32_t flags = get_word(copy + 12);
    uint32_t group_obj = get_word(copy + 16);
    size_t ncopied = get_word(copy + 20);
    size_t path_length = get_word(copy + 24);
    size_t at = 4 * IMAGE_PROFILE_WORDS;
    if ((length - at) / 4 < ncopied || length - at - 4 * ncopied < path_length) {
        tex_fatal(s, "This can't happen (an image's profile)");
    }
    const uint8_t *objects = copy + at;
    char *path = xmalloc(path_length + 1);
    memcpy(path, copy + at + 4 * ncopied, path_length);
    path[path_length] = 0;
    const uint8_t *keys = copy + at + 4 * ncopied + path_length;
    size_t keys_length = length - at - 4 * ncopied - path_length;
    PdfDoc doc = {0, NULL, 0};
    if (path_length > 0) {
        pdfdoc_load(s, path, &doc);
    }
    /* the objects of the file not copied since it was opened: each takes a number, the dictionaries go into object streams, and a
     * replaced font writes an encoding and refers to its font descriptor (one for each font file, slant and extend of the document,
     * with a number for itself and one for its font name) */
    uint32_t *fresh = NULL;
    size_t nfresh = 0;
    if (ncopied > 0) {
        fresh = xmalloc((ncopied + 1) * sizeof *fresh);
    }
    size_t key_at = 0;
    for (size_t i = 0; i < ncopied; ++i) {
        uint32_t word = get_word(objects + 4 * i);
        uint32_t number = word >> 2;
        bool font = (word & IMAGE_COPIED_FONT) != 0;
        size_t line = 0;
        bool has_key = false;
        if (font) {
            has_key = next_font_key(keys, keys_length, &key_at, &line);
        }
        bool known = copied_has(doc.copied, doc.ncopied, number);
        if (!known) {
            fresh[nfresh] = number;
            nfresh += 1;
            numbers += 1;
            if ((word & IMAGE_COPIED_STREAM) == 0) {
                level2 += 1;
            }
            if (font) {
                numbers += 1;
                level1 += 1;
                if (has_key && line > 0 && destination_numbered(s, 2, keys + key_at, line)) {
                    numbers += 2;
                }
            }
        }
        if (has_key) {
            key_at += line + 1;
        }
    }
    long streamed = level2 * pdf_streamed(s, 2) + level1 * pdf_streamed(s, 1);
    switch (group) {
    case IMAGE_WRITE_NO_GROUP:
        break;
    case IMAGE_WRITE_GROUP_OBJECT:
        streamed += pdf_streamed(s, 2);             /* (the group as an object of its own, under the page's group number) */
        break;
    case IMAGE_WRITE_GROUP_INLINE:
        if ((flags & IMAGE_PROFILE_GROUP_REF) != 0 && !copied_has(doc.copied, doc.ncopied, group_obj)) {
            bool listed = false;
            for (size_t k = 0; k < nfresh && !listed; ++k) {
                listed = fresh[k] == group_obj;
            }
            if (!listed) {
                numbers += 1;                       /* (copied as it is: the reference is an object copied) */
                streamed += pdf_streamed(s, 2);
                if (fresh == NULL) {
                    fresh = xmalloc(sizeof *fresh);
                }
                fresh[nfresh] = group_obj;
                nfresh += 1;
            }
        }
        break;
    }
    if ((flags & IMAGE_PROFILE_PNG_GROUP) != 0 && psv(s, PS_PNGGROUP) != 0 && psv(s, PS_TGROUP) == 0) {
        psw(s, PS_TGROUP, 1);
        streamed += pdf_streamed(s, 2);
    }
    if (path_length > 0) {
        /* the file stays open while another image of it is read and not written; when none is, pdfTeX forgets what it copied, but in
         * INITEX (writeimg.c, deleteimage: an image may be dumped to a format), where it keeps every file open */
        if (doc.live > 0) {
            doc.live -= 1;
        }
        if (!s->from_format) {
            doc.live = 1;
        }
        if (doc.live == 0) {
            free(doc.copied);
            doc.copied = NULL;
            doc.ncopied = 0;
        } else if (nfresh > 0) {
            doc.copied = xrealloc(doc.copied, (doc.ncopied + nfresh) * sizeof *doc.copied);
            memcpy(doc.copied + doc.ncopied, fresh, nfresh * sizeof *fresh);
            doc.ncopied += nfresh;
            qsort(doc.copied, doc.ncopied, sizeof *doc.copied, compare_u32);
        }
        pdfdoc_store(s, path, &doc);
    }
    free(fresh);
    free(path);
    free(copy);
    pdf_objects_add(s, numbers, streamed);
}

/* pdfTeX's warning as it writes an interlaced PNG of IMAGE_LARGE_INTERLACED_BYTES or more (writepng.c), the file named by the first
 * file_len bytes of `file`. */
void pdf_image_large_interlaced_warning(TexState *s, const char *file, size_t file_len) {
    print_ln(s);
    print_ln(s);
    print_str(s, "pdfTeX warning: pdftex (file ");
    for (size_t i = 0; i < file_len; ++i) {
        print_code(s, (uint8_t)file[i]);
    }
    print_str(s, "): large interlaced PNG might cause out of memory (use non-interlaced PNG to fix this)");
    print_ln(s);
}

bool pdf_ximage_pdfbox(TexState *s, long num, int32_t *box_w, int32_t *box_h) {
    if (num < 0 || num >= XOBJ_NUM_LIMIT) {
        return false;
    }
    uint32_t at = PS_XOBJDIM_BASE + 3 * (uint32_t)num;
    if ((unpack_high(psv(s, at)) & 0xff) != XOBJ_IMAGE) {
        return false;
    }
    Value box = psv(s, at + 2);
    *box_w = unpack_high(box);
    *box_h = unpack_low(box);
    return *box_w != 0 || *box_h != 0;
}

static long dest_objnum(TexState *s, long id) {
    if (id < -65535 || id > 65535) pdf_fatal_error(s, "ext1", "destination number out of range");
    uint32_t cell = PS_DESTOBJ_BASE + (uint32_t)(id + 65536);
    long n = (long)psv(s, cell);
    if (!n) { n = pdf_allocate_object_number(s); psw(s, cell, n); }
    return n;
}

static bool dvi_mode(TexState *s) { return (long)cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0; }

static void put_text(StrBuf *b, const char *t) { strbuf_append_text(b, t); }
static void put_str_lit(StrBuf *b, const uint8_t *d, size_t n) {         /* (…) with the escapes a PDF string needs */
    strbuf_append(b, '(');
    for (size_t i = 0; i < n; ++i) {
        if (d[i] == '(' || d[i] == ')' || d[i] == '\\') strbuf_append(b, '\\');
        strbuf_append(b, d[i]);
    }
    strbuf_append(b, ')');
}

static StrBuf *scan_text(TexState *s) {                                   /* ⟨general text⟩, expanded, printed */
    TokList *l = scan_toks(s, false, true);
    StrBuf *t = sb_new(s);
    text_of(s, l, t);
    toklist_release(l);
    return t;
}

/* ---- \pdfobj, \pdfrefobj ---- */

static void push_item(TexState *s, PdfItem *item) { pdf_ship(s, item); }

/* ---- \pdfnames, \pdftrailer, \pdfmapfile, \pdfmapline ---- */

void pdf_text_item_command(TexState *s, int kind) {
    if (dvi_mode(s)) {
        TokList *l = scan_toks(s, false, true);
        toklist_release(l);
        pdf_warn(s, false, kind == PI_NAMES ? "\\pdfnames" : "\\pdftrailer", "not allowed in DVI mode (\\pdfoutput <= 0); ignoring it", NULL, "");
        return;
    }
    StrBuf *text = scan_text(s);
    PdfItem *item = pdf_item_new(kind);
    pdf_item_text(item, text->data, text->length);
    sb_free(s, text);
    push_item(s, item);
}

/* \pdfmapfile {[+-=]file} and \pdfmapline {[+-=]line}, read at once as pdfTeX does (mapfile.c, process_map_item): one blank is
 * skipped before and after the prefix, a file name ends at a blank. '+' adds the lines (mode 0), '-' removes them (1), '=' replaces
 * (2); no prefix adds, and if pdftex.map was not read yet it never is. pdf_map_accept keeps the lines taken in the item. */
void pdf_map_command(TexState *s, bool is_file) {
    StrBuf *text = scan_text(s);
    if (dvi_mode(s)) {
        sb_free(s, text);
        return;
    }
    size_t at = 0;
    int mode = 0;
    bool flush_default = false;
    if (at < text->length && text->data[at] == ' ') {
        at += 1;
    }
    if (at < text->length && text->data[at] == '+') {
        at += 1;
    } else if (at < text->length && text->data[at] == '-') {
        mode = 1;
        at += 1;
    } else if (at < text->length && text->data[at] == '=') {
        mode = 2;
        at += 1;
    } else {
        flush_default = true;
    }
    if (at < text->length && text->data[at] == ' ') {
        at += 1;
    }
    size_t stop = text->length;
    if (is_file) {
        stop = at;
        while (stop < text->length && text->data[stop] != ' ') {
            stop += 1;
        }
    }
    pdf_map_begin(s, flush_default);
    if (stop == at) {
        sb_free(s, text);
        return;
    }
    PdfItem *item = pdf_item_new(PI_MAP);
    item->flags = (uint32_t)mode;
    if (!is_file) {
        pdf_map_accept(s, item, mode, NULL, text->data + at, stop - at);
        sb_free(s, text);
        push_item(s, item);
        return;
    }
    char *name = xmalloc(stop - at + 1);
    memcpy(name, text->data + at, stop - at);
    name[stop - at] = 0;
    sb_free(s, text);
    char *path = NULL;
    char why[1024];
    if (tree_get(&s->map_tree, "fonts/map", name, &path, why, sizeof why) == TREE_FAILED) {
        free(name);                                         /* (before the jump that ends the job) */
        pdf_item_release(item);
        tex_fetch_failed(s, why);
    }
    uint8_t *data = NULL;
    size_t length = 0;
    if (path == NULL || !file_read_all(path, &data, &length)) {
        pdf_map_missing(s, name);
        free(name);
        free(path);
        pdf_item_release(item);
        return;
    }
    pdf_map_accept(s, item, mode, path, data, length);
    free(data);
    free(path);
    free(name);
    push_item(s, item);
}

/* \pdfobj [reserveobjnum | useobjnum n] [stream [attr {…}]] [file] {…}; immediate objects are written at once */
void pdf_obj_command(TexState *s, bool immediate) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfobj", "not allowed in DVI mode (\\pdfoutput <= 0)");
    if (scan_keyword(s, "reserveobjnum")) { psw(s, PS_LASTOBJ, pdf_allocate_object_number(s)); return; }
    long n;
    if (scan_keyword(s, "useobjnum")) {
        n = scan_int(s);
        if (n <= 0 || n > objects_now(s)) pdf_fatal_error(s, "ext1", "invalid object number");
    } else n = pdf_allocate_object_number(s);
    uint32_t flags = immediate ? OBJF_IMMEDIATE : 0;
    StrBuf *attr = NULL;
    if (scan_keyword(s, "stream")) {
        flags |= OBJF_STREAM;
        if (scan_keyword(s, "attr")) attr = scan_text(s);
    }
    bool file = scan_keyword(s, "file");
    StrBuf *body = scan_text(s);
    if (file) {
        char *name = xmalloc(body->length + 1);
        memcpy(name, body->data, body->length);
        name[body->length] = 0;
        char *found;
        uint8_t *data;
        size_t length;
        if (!find_input_file(s, name, &found, &data, &length, false)) {
            free(name);
            pdf_fatal_error(s, "ext5", "cannot open file for embedding");
        }
        free(found);
        if (immediate) {
            /* pdfTeX names the file in the log as it copies it into the object: at once for an immediate object (pdf_write_obj) */
            print_str(s, "<<");
            for (const char *q = name; *q != 0; ++q) {
                print_code(s, (uint8_t)*q);
            }
            print_str(s, ">>");
        }
        free(name);
        body->length = 0;
        for (size_t i = 0; i < length; ++i) strbuf_append(body, data[i]);
        free(data);
    }
    PdfItem *item = pdf_item_new(PI_OBJ);
    item->num = n;
    item->flags = flags;
    /* an \immediate stream is written now, deflated by the \pdfcompresslevel in force here (hyperxmp writes its XMP packet with 0) */
    item->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
    if (attr) { item->attr_off = pdf_item_text(item, attr->data, attr->length); item->attr_len = (uint32_t)attr->length; sb_free(s, attr); }
    item->res_off = pdf_item_text(item, body->data, body->length);
    item->res_len = (uint32_t)body->length;
    sb_free(s, body);
    psw(s, PS_LASTOBJ, n);
    push_item(s, item);
    /* pdfTeX writes an \immediate object at once (a dictionary into an object stream), and any other one when the first page or form
     * that refers to it with \pdfrefobj is shipped (pdf_object_referred) */
    if (immediate) {
        pdf_check_version(s);
        if ((flags & OBJF_STREAM) == 0) {
            pdf_object_written(s, 1);
        }
        object_state_set(s, n, OBJECT_WRITTEN);
    } else if ((flags & OBJF_STREAM) != 0) {
        object_state_set(s, n, OBJECT_STREAM_PENDING);
    } else {
        object_state_set(s, n, OBJECT_PENDING);
    }
}

/* A page or a form being shipped refers to object n with \pdfrefobj: pdfTeX writes it now unless it was written. */
void pdf_object_referred(TexState *s, long n) {
    ObjectState state = object_state_get(s, n);
    switch (state) {
    case OBJECT_NONE:
    case OBJECT_WRITTEN:
        return;
    case OBJECT_PENDING:
        pdf_object_written(s, 1);
        object_state_set(s, n, OBJECT_WRITTEN);
        return;
    case OBJECT_STREAM_PENDING:
        object_state_set(s, n, OBJECT_WRITTEN);
        return;
    }
}

void pdf_refobj_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfrefobj", "not allowed in DVI mode (\\pdfoutput <= 0)");
    long n = scan_int(s);
    if (n <= 0 || n > objects_now(s)) pdf_fatal_error(s, "ext1", "invalid object number");
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_REFOBJ;
    w->a = (int32_t)n;
    tail_append(s, w);
}

/* ---- actions: user, goto, thread ----
 * The text of an action is what goes after "/A " (a dictionary) or, for a user action, the raw text; `*name` receives the
 * destination name a goto refers to (so that the writer can make a fixed destination when none exists). */
typedef struct { bool user; StrBuf *text; StrBuf *name; StrBuf *display; } Action;

static bool action_scan(TexState *s, Action *a, bool optional) {
    a->user = false;
    a->text = sb_new(s);
    a->name = NULL;
    a->display = sb_new(s);
    if (scan_keyword(s, "user")) {
        a->user = true;
        StrBuf *t = scan_text(s);
        for (size_t i = 0; i < t->length; ++i) strbuf_append(a->text, t->data[i]);
        put_text(a->display, "user{");
        for (size_t i = 0; i < t->length; ++i) strbuf_append(a->display, t->data[i]);
        put_text(a->display, "}");
        sb_free(s, t);
        return true;
    }
    if (scan_keyword(s, "thread")) tex_unsupported(s, "an article thread action (\\pdfthread)");
    if (!scan_keyword(s, "goto")) {
        if (optional) { sb_free(s, a->text); sb_free(s, a->display); a->text = a->display = NULL; return false; }
        pdf_fatal_error(s, "ext1", "action type missing");
    }
    StrBuf *file = NULL;
    if (scan_keyword(s, "file")) {
        file = scan_text(s);
        put_text(a->display, "file{");
        for (size_t i = 0; i < file->length; ++i) strbuf_append(a->display, file->data[i]);
        put_text(a->display, "} ");
    }
    StrBuf *dest = sb_new(s);                                      /* the value of /D */
    bool page_style = false;
    if (scan_keyword(s, "name")) {
        StrBuf *t = scan_text(s);
        strbuf_append(dest, '(');
        for (size_t i = 0; i < t->length; ++i) strbuf_append(dest, t->data[i]);
        strbuf_append(dest, ')');
        put_text(a->display, "goto name{");
        for (size_t i = 0; i < t->length; ++i) strbuf_append(a->display, t->data[i]);
        put_text(a->display, "}");
        if (file) sb_free(s, t); else a->name = t;     /* (a destination of another file is not one of ours) */
    } else if (scan_keyword(s, "num")) {
        if (file) pdf_fatal_error(s, "ext1", "`goto' option cannot be used with both `file' and `num'");
        long id = scan_int(s);
        char tmp[32];
        snprintf(tmp, sizeof tmp, "%ld 0 R", dest_objnum(s, id));
        put_text(dest, tmp);
        snprintf(tmp, sizeof tmp, "goto num%ld", id);
        put_text(a->display, tmp);
    } else if (scan_keyword(s, "page")) {
        long pg = scan_int(s);
        if (pg <= 0) pdf_fatal_error(s, "ext1", "page number must be positive");
        StrBuf *t = scan_text(s);
        char tmp[48];
        if (file) snprintf(tmp, sizeof tmp, "[%ld ", pg - 1);
        else snprintf(tmp, sizeof tmp, "[%ld 0 R ", pdf_page_objnum(s, pg));
        put_text(dest, tmp);
        for (size_t i = 0; i < t->length; ++i) strbuf_append(dest, t->data[i]);
        put_text(dest, "]");
        snprintf(tmp, sizeof tmp, "page%ld{", pg);
        put_text(a->display, tmp);
        for (size_t i = 0; i < t->length; ++i) strbuf_append(a->display, t->data[i]);
        put_text(a->display, "}");
        sb_free(s, t);
        page_style = true;
    } else pdf_fatal_error(s, "ext1", "goto action needs `name', `num' or `page'");
    (void)page_style;
    int window = -1;                      /* (the keywords are looked for with or without a file, which also skips the spaces after the action) */
    if (scan_keyword(s, "newwindow")) window = 1;
    else if (scan_keyword(s, "nonewwindow")) window = 0;
    if (window >= 0) {                    /* a keyword that was found is followed by one optional space */
        get_x_token(s);
        if (s->cur_cmd != CAT_SPACER) back_input(s);
    }
    if (window >= 0 && !file) pdf_fatal_error(s, "ext1", "`newwindow' and `nonewwindow' need `file'");
    put_text(a->text, "<<");
    if (file) {
        put_text(a->text, " /F ");
        put_str_lit(a->text, file->data, file->length);
        sb_free(s, file);
        if (window >= 0) put_text(a->text, window ? " /NewWindow true" : " /NewWindow false");
    }
    put_text(a->text, file ? " /S /GoToR /D " : " /S /GoTo /D ");
    for (size_t i = 0; i < dest->length; ++i) strbuf_append(a->text, dest->data[i]);
    put_text(a->text, " >>");
    sb_free(s, dest);
    return true;
}

static void action_free(TexState *s, Action *a) {
    if (a->text) sb_free(s, a->text);
    if (a->display) sb_free(s, a->display);
    if (a->name) sb_free(s, a->name);
}

/* ---- rule specifications (width, height, depth) ---- */

static void scan_dims(TexState *s, Node *w) {
    w->width = w->height = w->depth = (int32_t)NULL_FLAG;
    for (;;) {
        if (scan_keyword(s, "width")) { scan_normal_dimen(s); w->width = (int32_t)s->cur_val; }
        else if (scan_keyword(s, "height")) { scan_normal_dimen(s); w->height = (int32_t)s->cur_val; }
        else if (scan_keyword(s, "depth")) { scan_normal_dimen(s); w->depth = (int32_t)s->cur_val; }
        else break;
    }
}

static void need_hmode(TexState *s, const char *name) {
    if (abs(s->mode) == VMODE_ID) {
        char msg[96];
        snprintf(msg, sizeof msg, "%s cannot be used in vertical mode", name);
        pdf_fatal_error(s, "ext1", msg);
    }
}

/* ---- \pdfannot, \pdfstartlink, \pdfendlink ---- */

/* \pdfannot (roadmap 5.46). pdfTeX gives an annotation the counter's next number when it is scanned; here an annotation made inside a
 * list being built takes none, as a link (pdf_last_link), unless \pdflastannot asks for it while that list is still being built. One
 * made in outer vertical mode is numbered at once: a unit may end between it and a read of \pdflastannot. `reserveobjnum` and
 * `useobjnum` behave as in pdfTeX. */
void pdf_annot_command(TexState *s) {
    if (dvi_mode(s)) {
        pdf_fatal_error(s, "\\pdfannot", "not allowed in DVI mode (\\pdfoutput <= 0)");
    }
    if (scan_keyword(s, "reserveobjnum")) {
        s->annot_unnumbered = NULL;
        psw(s, PS_LASTANNOT, pdf_allocate_object_number(s));
        return;
    }
    long n = 0;
    bool numbered = false;
    if (scan_keyword(s, "useobjnum")) {
        n = scan_int(s);
        if (n <= 0 || n > objects_now(s)) {
            pdf_fatal_error(s, "ext1", "invalid object number");
        }
        numbered = true;
    }
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_ANNOT;
    scan_dims(s, w);
    w->toks = scan_toks(s, false, true);
    if (!numbered && s->nest_len == 1) {
        n = pdf_allocate_object_number(s);
        numbered = true;
    }
    if (numbered) {
        w->a = (int32_t)n;
        s->annot_unnumbered = NULL;
        psw(s, PS_LASTANNOT, n);
    } else {
        w->a = 0;                                                  /* (its number is not known yet: pdf_last_annot) */
        pdf_objects_add(s, 1, 0);
        s->annot_mark_objects = s->objects_added;
        s->annot_mark_streamed = s->streamed_added;
        psw(s, PS_LASTANNOT, LASTANNOT_UNNUMBERED);
    }
    tail_append(s, w);
    if (!numbered) {
        s->annot_unnumbered = w;
    }
}

void pdf_startlink_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfstartlink", "not allowed in DVI mode (\\pdfoutput <= 0)");
    need_hmode(s, "\\pdfstartlink");
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_STARTLINK;
    scan_dims(s, w);
    StrBuf *attr = NULL;
    if (scan_keyword(s, "attr")) attr = scan_text(s);
    Action a;
    action_scan(s, &a, false);
    StrBuf *packed = sb_new(s);                                    /* name SOH attr SOH display SOH action */
    if (a.name) for (size_t i = 0; i < a.name->length; ++i) strbuf_append(packed, a.name->data[i]);
    strbuf_append(packed, 1);
    if (attr) for (size_t i = 0; i < attr->length; ++i) strbuf_append(packed, attr->data[i]);
    strbuf_append(packed, 1);
    for (size_t i = 0; i < a.display->length; ++i) strbuf_append(packed, a.display->data[i]);
    strbuf_append(packed, 1);
    for (size_t i = 0; i < a.text->length; ++i) strbuf_append(packed, a.text->data[i]);
    w->text = xmalloc(packed->length + 1);
    memcpy(w->text, packed->data, packed->length);
    w->text[packed->length] = 0;
    w->b = a.user ? 1 : 0;
    w->a = 0;                                                      /* (its number is not known yet: pdf_last_link) */
    pdf_objects_add(s, 1, 0);
    s->link_mark_objects = s->objects_added;
    s->link_mark_streamed = s->streamed_added;
    psw(s, PS_LASTLINK, LASTLINK_UNNUMBERED);
    sb_free(s, packed);
    if (attr) sb_free(s, attr);
    action_free(s, &a);
    tail_append(s, w);
    s->link_unnumbered = w;
}

/* Gives `pending` (the node of a \pdfstartlink or a \pdfannot whose number is not known) the number pdfTeX gave it when it was scanned:
 * the counter now, less what was added since (`mark_objects`, `mark_streamed`: s->objects_added and s->streamed_added just after it
 * took its number). The node must still be on a list being built (the nest above the outer list, innermost first); it is replaced there
 * by a copy holding the number, since the one on the list may be shared with a recorded box. A node whose list is finished cannot be
 * numbered any more: the fatal error `finished` names the primitive. */
static long number_pending(TexState *s, Node *pending, const char *finished, long mark_objects, long mark_streamed) {
    NodeVec *holder = NULL;
    size_t at = 0;
    if (pending != NULL) {
        for (size_t k = s->nest_len; k > 1 && holder == NULL; --k) {
            NodeVec *v = &s->nest[k - 1].list;
            for (size_t i = v->count; i > 0; --i) {
                if (v->items[i - 1] == pending) {
                    holder = v;
                    at = i - 1;
                    break;
                }
            }
        }
    }
    if (holder == NULL) {
        pdf_fatal_error(s, "ext1", finished);
    }
    long taken = counter_read(s, PS_OBJPTR) - (s->objects_added - mark_objects);
    long streamed = counter_read(s, PS_OBJSTM_OBJS) - (s->streamed_added - mark_streamed);
    long n = taken + (streamed + 99) / 100;
    Node *numbered = node_clone(pending);
    numbered->a = (int32_t)n;
    holder->items[at] = numbered;
    node_release(pending);
    return n;
}

/* \pdflastlink (roadmap 5.43). pdfTeX gives a link its object number when \pdfstartlink is scanned. A link here takes it without
 * reading the counter (pdf_objects_add), so that a link added to a document does not make every later unit that makes a link run again;
 * the writer numbers it (pdfout.c, as the pieces that continue a link), unless the document asks for it. The first \pdflastlink after
 * the link works out the number it took and puts that in its node (number_pending). */
long pdf_last_link(TexState *s) {
    Value last = psv(s, PS_LASTLINK);
    if (last != LASTLINK_UNNUMBERED) {
        return (long)last;
    }
    long n = number_pending(s, s->link_unnumbered,
                            "\\pdflastlink asked for the number of a link whose list is finished (NuTeX numbers a link only while its list is being built)",
                            s->link_mark_objects, s->link_mark_streamed);
    s->link_unnumbered = NULL;
    psw(s, PS_LASTLINK, n);
    return n;
}

/* \pdflastannot (roadmap 5.46): as \pdflastlink, for an annotation made inside a list being built (pdf_annot_command). */
long pdf_last_annot(TexState *s) {
    Value last = psv(s, PS_LASTANNOT);
    if (last != LASTANNOT_UNNUMBERED) {
        return (long)last;
    }
    long n = number_pending(s, s->annot_unnumbered,
                            "\\pdflastannot asked for the number of an annotation whose list is finished (NuTeX numbers an annotation only while its list is being built)",
                            s->annot_mark_objects, s->annot_mark_streamed);
    s->annot_unnumbered = NULL;
    psw(s, PS_LASTANNOT, n);
    return n;
}

void pdf_endlink_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfendlink", "not allowed in DVI mode (\\pdfoutput <= 0)");
    need_hmode(s, "\\pdfendlink");
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_ENDLINK;
    tail_append(s, w);
}

void pdf_runninglink_command(TexState *s, bool on) {
    if (dvi_mode(s)) return;
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_RUNNINGLINK;
    w->a = on;
    tail_append(s, w);
}

/* ---- \pdfdest ---- */

static bool destination_claim(TexState *s, const Node *destination, bool claim);

void pdf_dest_command(TexState *s) {
    if (dvi_mode(s)) {
        pdf_fatal_error(s, "\\pdfdest", "not allowed in DVI mode (\\pdfoutput <= 0)");
    }
    Node *destination = node_new(&s->nodes, N_WHATSIT);
    destination->subtype = WS_PDF_DEST;
    destination->width = (int32_t)NULL_FLAG;
    destination->height = (int32_t)NULL_FLAG;
    destination->depth = (int32_t)NULL_FLAG;
    if (scan_keyword(s, "num")) {
        long number = scan_int(s);
        if (number <= 0) {
            pdf_fatal_error(s, "ext1", "num identifier must be positive");
        }
        destination->a = (int32_t)number;
        (void)dest_objnum(s, number);
    } else if (scan_keyword(s, "name")) {
        StrBuf *name = scan_text(s);
        destination->a = -1;
        destination->text = xmalloc(name->length + 1);
        memcpy(destination->text, name->data, name->length);
        destination->text[name->length] = 0;
        sb_free(s, name);
    } else {
        pdf_fatal_error(s, "ext1", "identifier type missing");
    }
    /* Longest spellings first: scan_keyword does not require a word boundary. */
    static const char *const spelling[] = {"fitbh", "fitbv", "fitb", "fith", "fitv", "fitr", "fit", "xyz"};
    static const int kind[] = {DEST_FITBH, DEST_FITBV, DEST_FITB, DEST_FITH, DEST_FITV, DEST_FITR, DEST_FIT, DEST_XYZ};
    bool found = false;
    for (size_t i = 0; i < sizeof kind / sizeof kind[0]; ++i) {
        if (scan_keyword(s, spelling[i])) {
            destination->b = kind[i];
            found = true;
            break;
        }
    }
    if (!found) {
        pdf_fatal_error(s, "ext1", "destination type missing");
    }
    if (destination->b == DEST_FITR) {
        scan_dims(s, destination);
    } else if (destination->b == DEST_XYZ && scan_keyword(s, "zoom")) {
        destination->shift = (int32_t)scan_int(s);
        destination->b |= 0x100;
    } else if (destination->b != DEST_XYZ) {
        get_x_token(s);
        if (s->cur_cmd != CAT_SPACER) {
            back_input(s);
        }
    }
    if (destination_claim(s, destination, false)) {
        tail_append(s, destination);
    } else {
        node_release(destination);
    }
}

/* Ship-time identity, not scanner order: unshipped boxes do not claim a name.
 * The chain root is a cell, so replaying a page sees exactly its prior set. */
static bool destination_claim(TexState *s, const Node *destination, bool claim) {
    bool numbered = destination->a >= 0;
    uint8_t number[4];
    const uint8_t *key = (const uint8_t *)"";
    size_t length = 0;
    if (numbered) {
        uint32_t value = (uint32_t)destination->a;
        for (int i = 0; i < 4; ++i) {
            number[i] = (uint8_t)(value >> (8 * i));
        }
        key = number;
        length = sizeof number;
    } else if (destination->text) {
        key = (const uint8_t *)destination->text;
        length = strlen(destination->text);
    }
    /* the bucket of the identifier: FNV-1a over the kind and the bytes */
    uint64_t hash = 1469598103934665603ull;
    hash = (hash ^ (uint64_t)(numbered ? 1u : 0u)) * 1099511628211ull;
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ key[i]) * 1099511628211ull;
    }
    uint32_t bucket_cell = PS_DESTSEEN_BASE + (uint32_t)(hash % PS_DESTSEEN_BUCKETS);
    uint32_t root = 0;
    if (rec_fault_dest_seen()) {
        root = (uint32_t)cell_peek(s, CELL(REGION_PSEUDO, bucket_cell));
    } else {
        root = (uint32_t)psv(s, bucket_cell);
    }
    for (uint32_t id = root; id != 0;) {
        const HyphNode *entry = ident_node(s, id);
        if (entry->lang == numbered && entry->length == length && memcmp(entry->data, key, length) == 0) {
            if (s->unicode) {
                return false;           /* (xdvipdfmx keeps the first too, and says so only on its own output, not in the log) */
            }
            print_ln(s);
            print_str(s, "pdfTeX warning (ext4): destination with the same identifier (");
            if (numbered) {
                print_str(s, "num");
                print_int(s, destination->a);
            } else {
                print_str(s, "name{");
                for (size_t i = 0; i < length; ++i) {
                    print_char(s, key[i]);
                }
                print_char(s, '}');
            }
            print_str(s, ") has been already used, duplicate ignored");
            show_context(s);
            history_at_least(s, HISTORY_WARNING);
            return false;
        }
        id = entry->parent;
    }
    if (claim) {
        uint32_t next = ident_intern(s, root, HK_DEST_SEEN_, numbered, key, length);
        psw(s, bucket_cell, next);
    }
    return true;
}

bool pdf_dest_accept(TexState *s, const Node *destination) {
    return destination_claim(s, destination, true);
}

/* ---- \pdfoutline ---- */

/* The text of an outline's action, packed as for a link: name SOH action; flag 1 = user. */
void pdf_outline_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfoutline", "not allowed in DVI mode (\\pdfoutput <= 0)");
    StrBuf *attr = NULL;
    if (scan_keyword(s, "attr")) attr = scan_text(s);
    Action a;
    bool have = action_scan(s, &a, true);
    long count = 0;
    if (scan_keyword(s, "count")) count = scan_int(s);
    StrBuf *title = scan_text(s);
    /* pdfTeX writes the action and the title at once, and takes a number for the outline entry between them (written at the end) */
    pdf_check_version(s);
    pdf_objects_add(s, 3, 2 * pdf_streamed(s, 1));
    if (have && a.name) {
        pdf_destination_name_used(s, a.name->data, a.name->length);
    }
    PdfItem *item = pdf_item_new(PI_OUTLINE);
    item->num = count;
    StrBuf *act = sb_new(s);                                       /* name SOH attr SOH action */
    if (have && a.name) for (size_t i = 0; i < a.name->length; ++i) strbuf_append(act, a.name->data[i]);
    strbuf_append(act, 1);
    if (attr) for (size_t i = 0; i < attr->length; ++i) strbuf_append(act, attr->data[i]);
    strbuf_append(act, 1);
    if (have) for (size_t i = 0; i < a.text->length; ++i) strbuf_append(act, a.text->data[i]);
    item->attr_off = pdf_item_text(item, title->data, title->length);
    item->attr_len = (uint32_t)title->length;
    item->res_off = pdf_item_text(item, act->data, act->length);
    item->res_len = (uint32_t)act->length;
    item->flags = (have ? 1u : 0u) | (have && a.user ? 2u : 0u);
    sb_free(s, act);
    sb_free(s, title);
    if (attr) sb_free(s, attr);
    if (have) action_free(s, &a);
    push_item(s, item);
}

/* ---- \pdfsavepos, \pdfpageref ---- */

void pdf_savepos_command(TexState *s) {
    /* (XeTeX's \pdfsavepos works whatever \pdfoutput is: a Unicode document has it) */
    if (dvi_mode(s) && !s->unicode) {
        pdf_fatal_error(s, "\\pdfsavepos", "not allowed in DVI mode (\\pdfoutput <= 0)");
    }
    Node *w = node_new(&s->nodes, N_WHATSIT);
    w->subtype = WS_PDF_SAVEPOS;
    tail_append(s, w);
}

long pdf_pageref(TexState *s) {
    long n = scan_int(s);
    if (n <= 0) pdf_fatal_error(s, "ext1", "page number must be positive");
    return pdf_page_objnum(s, n);
}

/* \pdfcatalog {…} [openaction ⟨action⟩]: the text and the action as one item */
void pdf_catalog_command(TexState *s) {
    if (dvi_mode(s)) { TokList *l = scan_toks(s, false, true); toklist_release(l); pdf_warn(s, false, "\\pdfcatalog", "not allowed in DVI mode (\\pdfoutput <= 0); ignoring it", NULL, ""); return; }
    StrBuf *text = scan_text(s);
    if (scan_keyword(s, "openaction")) {
        Action a;
        action_scan(s, &a, false);
        /* pdfTeX writes the action as an object at once */
        pdf_check_version(s);
        pdf_objects_add(s, 1, pdf_streamed(s, 1));
        if (a.name) {
            pdf_destination_name_used(s, a.name->data, a.name->length);
        }
        put_text(text, a.user ? " /OpenAction << " : " /OpenAction ");
        for (size_t i = 0; i < a.text->length; ++i) strbuf_append(text, a.text->data[i]);
        if (a.user) put_text(text, " >>");
        action_free(s, &a);
    }
    PdfItem *item = pdf_item_new(PI_CATALOG);
    pdf_item_text(item, text->data, text->length);
    sb_free(s, text);
    push_item(s, item);
}

/* \pdfxform [attr {…}] [resources {…}] ⟨register⟩: the form takes its number now; pdfTeX ships it at once for \immediate, and otherwise
 * when the first page or form that uses it is shipped (pdf_xform_ship). Until then its box is the cell FORM_BOX_CELL(n), which holds
 * it as a box register does, and its attr and resources an identity entry (PS_FORMTEXT_BASE + n): "attr SOH resources". What a
 * reference takes from it (its size) is written now. */
static void xform_finish(TexState *s, PdfItem *item, long num, bool immediate, const Node *box, const uint8_t *text, size_t length) {
    item->num = num;
    item->flags = immediate ? OBJF_IMMEDIATE : 0;
    item->bbox[0] = box->height;
    item->bbox[1] = box->depth;
    const uint8_t *soh = memchr(text, 1, length);
    if (soh == NULL) {
        tex_fatal(s, "This can't happen (form text)");
    }
    size_t attr_length = (size_t)(soh - text);
    size_t res_length = length - attr_length - 1;
    if (attr_length > 0) {
        item->attr_off = pdf_item_text(item, text, attr_length);
        item->attr_len = (uint32_t)attr_length;
    }
    if (res_length > 0) {
        item->res_off = pdf_item_text(item, soh + 1, res_length);
        item->res_len = (uint32_t)res_length;
    }
    push_item(s, item);
}

void pdf_xform_command(TexState *s, bool immediate) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfxform", "not allowed in DVI mode (\\pdfoutput <= 0)");
    StrBuf *attr = NULL, *res = NULL;
    if (scan_keyword(s, "attr")) attr = scan_text(s);
    if (scan_keyword(s, "resources")) res = scan_text(s);
    long n = scan_register_num(s);
    Node *box = box_fetch(s, n);
    if (!box) {
        if (attr) sb_free(s, attr);
        if (res) sb_free(s, res);
        pdf_fatal_error(s, "ext1", "\\pdfxform cannot be used with a void box");
    }
    StrBuf *text = sb_new(s);
    if (attr) {
        for (size_t i = 0; i < attr->length; ++i) {
            strbuf_append(text, attr->data[i]);
        }
        sb_free(s, attr);
    }
    strbuf_append(text, 1);
    if (res) {
        for (size_t i = 0; i < res->length; ++i) {
            strbuf_append(text, res->data[i]);
        }
        sb_free(s, res);
    }
    Node *held = node_retain(box);
    cell_set_keep_level(s, CELL(REGION_BOX, n), 0);                /* the box becomes void, at the same level */
    long num = pdf_allocate_object_number(s);
    if (num <= 0 || num >= (long)PS_FORM_LIMIT) {
        node_release(held);
        sb_free(s, text);
        pdf_fatal_error(s, "ext1", "form object number out of range");
    }
    xobject_dims_write(s, num, XOBJ_FORM, 0, held->width, held->height, held->depth, 0, 0);
    psw(s, PS_LASTXFORM, num);
    if (immediate) {
        PdfItem *item = ship_xform(s, held);
        xform_finish(s, item, num, true, held, text->data, text->length);
        node_release(held);
        sb_free(s, text);
        return;
    }
    uint32_t id = ident_intern(s, 0, HK_LINK_, 2, text->data, text->length);
    psw(s, PS_FORMTEXT_BASE + (uint32_t)num, id);
    sb_free(s, text);
    uint32_t index = box_intern(s, held);
    cell_set(s, FORM_BOX_CELL(num), index, true);
    toktab_drop_unheld(s, index);
}

bool pdf_xform_pending(TexState *s, long form) {
    if (form <= 0 || form >= (long)PS_FORM_LIMIT) {
        return false;
    }
    return cell_get(s, FORM_BOX_CELL(form)) != 0;
}

void pdf_xform_ship(TexState *s, long form) {
    uint32_t index = (uint32_t)cell_get(s, FORM_BOX_CELL(form));
    if (index == 0) {
        tex_fatal(s, "This can't happen (form shipped twice)");
    }
    Node *held = node_retain(s->toktab.boxes[index]);
    uint32_t id = (uint32_t)psv(s, PS_FORMTEXT_BASE + (uint32_t)form);
    if (id == 0) {
        tex_fatal(s, "This can't happen (form text)");
    }
    cell_set(s, FORM_BOX_CELL(form), 0, true);                     /* (shipped: a later page does not ship it again) */
    psw(s, PS_FORMTEXT_BASE + (uint32_t)form, 0);
    PdfItem *item = ship_xform(s, held);
    const HyphNode *entry = ident_node(s, id);
    xform_finish(s, item, form, false, held, entry->data, entry->length);
    node_release(held);
}

void pdf_refxform_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfrefxform", "not allowed in DVI mode (\\pdfoutput <= 0)");
    long n = scan_int(s);
    int32_t w = 0;
    int32_t h = 0;
    int32_t d = 0;
    if (!xobject_dims_read(s, n, XOBJ_FORM, &w, &h, &d)) {
        pdf_fatal_error(s, "ext1", "cannot find referenced object");
    }
    Node *r = node_new(&s->nodes, N_RULE);
    r->subtype = RULE_FORM;
    r->a = (int32_t)n;
    r->width = w; r->height = h; r->depth = d;
    tail_append(s, r);
}

/* pdfTeX's "!pdfTeX error: pdftex: …" (an error of its C code) and the end of the job */
static void c_style_fatal(TexState *s, const char *file, const char *what) {
    print_nl(s, file ? "!pdfTeX error: pdftex (file " : "!pdfTeX error: pdftex: ");
    if (file) { print_str(s, file); print_str(s, "): "); }
    print_str(s, what);
    print_ln(s);
    s->failed = true;
    s->exit_status = 1;
    s->c_style_fatal = true;
    history_at_least(s, HISTORY_FATAL);
    longjmp(s->jump, 1);
}

/* \pdfximage [width|height|depth ⟨dimen⟩] [attr {…}] [page n] [colorspace n] [mediabox|cropbox|bleedbox|trimbox|artbox] {file} */
static long image_item(TexState *s, const Image *img, const char *found, double w, double h, double d, bool immediate, StrBuf *attr,
                       PdfItem **made);

void pdf_ximage_command(TexState *s, bool immediate) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfximage", "not allowed in DVI mode (\\pdfoutput <= 0)");
    int32_t dims[3] = {(int32_t)NULL_FLAG, (int32_t)NULL_FLAG, (int32_t)NULL_FLAG};
    StrBuf *attr = NULL;
    long page = 1, colorspace = 0;
    int pagebox = 0;
    for (;;) {
        if (scan_keyword(s, "width")) { scan_normal_dimen(s); dims[0] = (int32_t)s->cur_val; }
        else if (scan_keyword(s, "height")) { scan_normal_dimen(s); dims[1] = (int32_t)s->cur_val; }
        else if (scan_keyword(s, "depth")) { scan_normal_dimen(s); dims[2] = (int32_t)s->cur_val; }
        else if (scan_keyword(s, "attr")) { if (attr) sb_free(s, attr); attr = scan_text(s); }
        else if (scan_keyword(s, "page")) page = scan_int(s);
        else if (scan_keyword(s, "colorspace")) colorspace = scan_int(s);
        else if (scan_keyword(s, "mediabox")) pagebox = 1;
        else if (scan_keyword(s, "cropbox")) pagebox = 2;
        else if (scan_keyword(s, "bleedbox")) pagebox = 3;
        else if (scan_keyword(s, "trimbox")) pagebox = 4;
        else if (scan_keyword(s, "artbox")) pagebox = 5;
        else if (scan_keyword(s, "named")) tex_unsupported(s, "\\pdfximage named (a page of a PDF by its name)");
        else break;
    }
    if (colorspace) tex_unsupported(s, "\\pdfximage colorspace");
    /* (pdfTeX's obsolete names: it warns once and takes their values for \pdfpagebox and \pdfinclusionerrorlevel) */
    if (int_par(s, INT_PDFOPTIONALWAYSUSEPDFPAGEBOX) != 0) {
        tex_unsupported(s, "\\pdfoptionalwaysusepdfpagebox");
    }
    if (int_par(s, INT_PDFOPTIONPDFINCLUSIONERRORLEVEL) != 0) {
        tex_unsupported(s, "\\pdfoptionpdfinclusionerrorlevel");
    }
    if (int_par(s, INT_PDFFORCEPAGEBOX) > 0) {
        tex_unsupported(s, "\\pdfforcepagebox");
    }
    StrBuf *name = scan_text(s);
    pdf_check_version(s);
    char *cname = xmalloc(name->length + 1);
    memcpy(cname, name->data, name->length);
    cname[name->length] = 0;
    sb_free(s, name);
    char *found = NULL;
    uint8_t *data = NULL;
    size_t length = 0;
    if (!find_input_file(s, cname, &found, &data, &length, false)) {
        char msg[400];
        snprintf(msg, sizeof msg, "cannot find image file %s", cname);
        free(cname);
        c_style_fatal(s, NULL, msg);
    }
    Image img;
    if (!image_read(s, data, length, (int)page, pagebox, &img)) {
        char msg[600], where[600];
        snprintf(msg, sizeof msg, "%s", img.error);
        snprintf(where, sizeof where, "%s", found);
        free(data); free(found); free(cname);
        image_free(&img);
        c_style_fatal(s, where, msg);
    }
    if (int_par(s, INT_PDFIMAGEAPPLYGAMMA) > 0 && img.kind == IMG_PNG) { free(data); free(found); free(cname); image_free(&img); tex_unsupported(s, "\\pdfimageapplygamma above zero (gamma correction of PNG files)"); }
    if (img.kind == IMG_PDF && int_par(s, INT_PDFINCLUSIONCOPYFONTS) > 0) { free(data); free(found); free(cname); image_free(&img); tex_unsupported(s, "\\pdfinclusioncopyfonts above zero"); }
    if (img.kind == IMG_PDF && length >= 8 && !memcmp(data, "%PDF-1.", 7) && data[7] >= '0' && data[7] <= '9' && data[7] - '0' > int_par(s, INT_PDFMINORVERSION)) {
        /* pdfTeX: a file of a later PDF version than the document is allowed to have (\pdfinclusionerrorlevel 0 makes it a warning) */
        if (int_par(s, INT_PDFINCLUSIONERRORLEVEL) > 0) { char m[200]; snprintf(m, sizeof m, "PDF inclusion: found PDF version <1.%c>, but at most version <1.%ld> allowed", data[7], (long)int_par(s, INT_PDFMINORVERSION)); char w[600]; snprintf(w, sizeof w, "%s", found); free(data); free(found); free(cname); image_free(&img); c_style_fatal(s, w, m); }
        print_ln(s);
        print_ln(s);
        print_str(s, "pdfTeX warning: pdftex (file ");
        print_str(s, found);
        print_str(s, "): PDF inclusion: found PDF version <1.");
        print_char(s, data[7]);
        print_str(s, ">, but at most version <1.");
        print_int(s, int_par(s, INT_PDFMINORVERSION));
        print_str(s, "> allowed");
        print_ln(s);
        history_at_least(s, HISTORY_WARNING);
    }
    free(data);
    /* the natural size, then the size asked for */
    double nw, nh;
    if (img.kind == IMG_PDF) { nw = img.box_w * 72.27 / 72.0 * 65536.0; nh = img.box_h * 72.27 / 72.0 * 65536.0; }
    else {
        long def = (long)int_par(s, INT_PDFIMAGERESOLUTION);
        long xr = img.xres ? img.xres : (def > 0 ? def : 72), yr = img.yres ? img.yres : (def > 0 ? def : 72);
        nw = img.px_w * 72.27 / (double)xr * 65536.0;
        nh = img.px_h * 72.27 / (double)yr * 65536.0;
    }
    double w, h, d = 0;
    if (dims[0] == (int32_t)NULL_FLAG && dims[1] == (int32_t)NULL_FLAG && dims[2] == (int32_t)NULL_FLAG) { w = nw; h = nh; }
    else if (dims[0] != (int32_t)NULL_FLAG && dims[1] != (int32_t)NULL_FLAG) {
        w = dims[0]; h = dims[1]; d = dims[2] == (int32_t)NULL_FLAG ? 0 : dims[2];
    } else if (dims[0] != (int32_t)NULL_FLAG) {                   /* only a width: the height follows the proportions (depth stays) */
        w = dims[0]; d = dims[2] == (int32_t)NULL_FLAG ? 0 : dims[2];
        h = nh * w / nw - d;
    } else {                                                      /* a height (and a depth): the width follows the total height */
        h = dims[1] == (int32_t)NULL_FLAG ? 0 : dims[1];
        d = dims[2] == (int32_t)NULL_FLAG ? 0 : dims[2];
        w = nw * (h + d) / nh;
        if (dims[1] == (int32_t)NULL_FLAG) { h = nh - d; w = nw; }
    }
    bool pdf_group = img.group == IMAGE_GROUP_PDF;
    bool group_warning = pdf_group && int_par(s, INT_PDFSUPPRESSWARNINGPAGEGROUP) <= 0;
    PdfItem *item = NULL;
    long num = image_item(s, &img, found, w, h, d, immediate, attr, &item);
    bool img_large_interlaced = img.large_interlaced;
    free(cname);
    image_free(&img);
    if (immediate) {
        /* pdfTeX writes the image now and names it in the log; a PDF page with a group copies it into its form, with the warning
         * of a group that is not the page's (no page is being shipped) */
        psw(s, PS_IMGWRITTEN_BASE + (uint32_t)num, psv(s, PS_IMGWRITTEN_BASE + (uint32_t)num) | IMGW_WRITTEN);
        if (pdf_group) {
            pdf_image_written(s, num, IMAGE_WRITE_GROUP_INLINE);
        } else {
            pdf_image_written(s, num, IMAGE_WRITE_NO_GROUP);
        }
        print_char(s, ' ');                             /* (pdfTeX's writeimage: " <%s", whatever the columns) */
        print_char(s, '<');
        for (size_t i = 0; i < item->lab_len; ++i) {
            print_code(s, item->text[item->lab_off + i]);
        }
        if (img_large_interlaced) {
            pdf_image_large_interlaced_warning(s, found, strlen(found));
        }
        if (group_warning) {
            print_ln(s);
            print_ln(s);
            print_str(s, "pdfTeX warning: pdftex (file ");
            print_str(s, found);
            print_str(s, "): PDF inclusion: multiple pdfs with page group included in a single page");
            print_ln(s);
        }
        print_char(s, '>');
    }
    free(found);
}

/* The image item of an image read from the file `found` (the path), of width w, height h and depth d (sp, rounded here): its object
 * number, which \pdfrefximage and the writer know it by. `attr` (or NULL) is the text of \pdfximage's attr, freed here. *made is the
 * item, kept by the writer. */
static long image_item(TexState *s, const Image *img, const char *found, double w, double h, double d, bool immediate, StrBuf *attr,
                       PdfItem **made) {
    long num = pdf_allocate_object_number(s);
    if (img->group == IMAGE_GROUP_PNG && psv(s, PS_PNGGROUP) == 0) {
        psw(s, PS_PNGGROUP, pdf_allocate_object_number(s));    /* (pdfTeX's read_png_info: one group for all such files) */
    }
    image_profile_write(s, num, img, found);
    if (img->kind == IMG_PDF) {
        pdfdoc_read(s, found);
    }
    PdfItem *item = pdf_item_new(PI_XIMAGE);
    item->num = num;
    item->count[0] = (long)img->nextra;                         /* (the objects copied from a PDF page: the writer numbers them) */
    item->flags = (immediate ? OBJF_IMMEDIATE : 0) | (img->raw ? OBJF_RAW : 0) | (img->mask_len ? OBJF_HASMASK : 0) | (img->kind == IMG_PDF ? OBJF_PDF : 0);
    item->width = (int32_t)(w + (w < 0 ? -0.5 : 0.5));
    item->bbox[0] = (int32_t)(h + (h < 0 ? -0.5 : 0.5));
    item->bbox[1] = (int32_t)(d + (d < 0 ? -0.5 : 0.5));
    item->bbox[2] = (int32_t)img->len;
    item->bbox[3] = (int32_t)img->mask_len;
    /* text pieces: the dictionary (with the user's /attr), the soft mask's dictionary, the label of the log, the copied objects */
    StrBuf *dict = sb_new(s);
    for (size_t k = 0; k < img->dict.length; ++k) strbuf_append(dict, img->dict.data[k]);
    if (attr) { strbuf_append(dict, '\n'); for (size_t k = 0; k < attr->length; ++k) strbuf_append(dict, attr->data[k]); sb_free(s, attr); }
    item->attr_off = pdf_item_text(item, dict->data, dict->length);
    item->attr_len = (uint32_t)dict->length;
    sb_free(s, dict);
    item->res_off = pdf_item_text(item, img->mask_dict.data, img->mask_dict.length);
    item->res_len = (uint32_t)img->mask_dict.length;
    {
        char label[1200];
        snprintf(label, sizeof label, "%s%s", found, img->copied ? " (PNG copy)" : img->label);
        item->lab_off = pdf_item_text(item, (const uint8_t *)label, strlen(label));
        item->lab_len = (uint32_t)strlen(label);
        item->count[5] = (long)strlen(found);
    }
    if (img->group == IMAGE_GROUP_PNG) {
        item->count[6] = (long)psv(s, PS_PNGGROUP);
    }
    if (img->group == IMAGE_GROUP_PDF) {
        item->count[3] = (long)pdf_item_text(item, img->group_text.data, img->group_text.length);
        item->count[4] = (long)img->group_text.length;
    }
    if (img->figure_fonts.length > 0) {
        item->count[7] = (long)pdf_item_text(item, img->figure_fonts.data, img->figure_fonts.length);
        item->count[8] = (long)img->figure_fonts.length;
    }
    item->blob = xmalloc(img->len + img->mask_len + img->extra.length + 1);
    memcpy(item->blob, img->data, img->len);
    if (img->mask_len) memcpy(item->blob + img->len, img->mask_data, img->mask_len);
    if (img->extra.length) memcpy(item->blob + img->len + img->mask_len, img->extra.data, img->extra.length);
    item->blob_len = img->len + img->mask_len + img->extra.length;
    item->width = (int32_t)item->width;
    /* a PDF page's natural size in sp (pdfTeX's image_width and image_height: the box in bp, rounded to sp as \pdfximage's natural
     * size is), which the writer scales the form by */
    int32_t box_w = 0;
    int32_t box_h = 0;
    if (img->kind == IMG_PDF) {
        double natural_w_sp = img->box_w * 72.27 / 72.0 * 65536.0;
        double natural_h_sp = img->box_h * 72.27 / 72.0 * 65536.0;
        box_w = (int32_t)(natural_w_sp + 0.5);
        box_h = (int32_t)(natural_h_sp + 0.5);
    }
    int image_flags = img->procset | img->group << 4;
    if (img->large_interlaced) {
        image_flags |= IMAGE_FLAG_LARGE_INTERLACED;
    }
    xobject_dims_write(s, num, XOBJ_IMAGE, image_flags, item->width, item->bbox[0], item->bbox[1], box_w, box_h);
    psw(s, PS_LASTXIMAGE, num);
    psw(s, PS_LASTXIMAGEPAGES, img->pages ? img->pages : 1);
    psw(s, PS_LASTXIMAGECOLORDEPTH, img->colordepth);
    push_item(s, item);
    *made = item;
    return num;
}

/* ---- XeTeX's pictures: \XeTeXpicfile and \XeTeXpdffile ----
 * XeTeX's load_picture: the picture's box (a PDF page's box, or a PNG's or JPEG's size: xepic.c) in points as single-precision
 * corners, transformed by the options in the order given (scaled, xscaled and yscaled in thousandths; a width or height asked for
 * scales to it when the options end), and the node is as wide and high as the corners' bounding box (D2Fix of its size), with no
 * depth. NuTeX makes the picture an image item of the writer, as \pdfximage does, and the node a rule of that size that shows the
 * image (\pdfrefximage): the image fills the box as XeTeX's transformation makes it fill it. Rotation (the rotated option) is not
 * implemented. */

typedef struct {
    float x, y;
} XePoint;

typedef struct {
    double a, b, c, d, x, y;
} XeTransform;

static void xe_transform_point(XePoint *p, const XeTransform *t) {
    double x = t->a * p->x + t->c * p->y + t->x;
    double y = t->b * p->x + t->d * p->y + t->y;
    p->x = (float)x;
    p->y = (float)y;
}

static void xe_concat(XeTransform *t1, const XeTransform *t2) {
    XeTransform r;
    r.a = t1->a * t2->a + t1->b * t2->c;
    r.b = t1->a * t2->b + t1->b * t2->d;
    r.c = t1->c * t2->a + t1->d * t2->c;
    r.d = t1->c * t2->b + t1->d * t2->d;
    r.x = t1->x * t2->a + t1->y * t2->c + t2->x;
    r.y = t1->x * t2->b + t1->y * t2->d + t2->y;
    *t1 = r;
}

static void xe_scale(XeTransform *t, double sx, double sy) {
    t->a = sx;
    t->b = 0.0;
    t->c = 0.0;
    t->d = sy;
    t->x = 0.0;
    t->y = 0.0;
}

/* the corners transformed by t2, and t2 after t */
static void xe_apply(XePoint corners[4], XeTransform *t, const XeTransform *t2) {
    for (int i = 0; i < 4; ++i) {
        xe_transform_point(&corners[i], t2);
    }
    xe_concat(t, t2);
}

static void xe_min_max(const XePoint corners[4], double *xmin, double *xmax, double *ymin, double *ymax) {
    *xmin = 1000000.0;
    *xmax = -1000000.0;
    *ymin = *xmin;
    *ymax = *xmax;
    for (int i = 0; i < 4; ++i) {
        if (corners[i].x < *xmin) {
            *xmin = corners[i].x;
        }
        if (corners[i].x > *xmax) {
            *xmax = corners[i].x;
        }
        if (corners[i].y < *ymin) {
            *ymin = corners[i].y;
        }
        if (corners[i].y > *ymax) {
            *ymax = corners[i].y;
        }
    }
}

/* the scaling to the width and height asked for (either may be 0: not asked for) */
static void xe_size_to(XePoint corners[4], XeTransform *t, double x_req, double y_req) {
    double xmin;
    double xmax;
    double ymin;
    double ymax;
    xe_min_max(corners, &xmin, &xmax, &ymin, &ymax);
    XeTransform t2;
    if (x_req == 0.0) {
        xe_scale(&t2, y_req / (ymax - ymin), y_req / (ymax - ymin));
    } else if (y_req == 0.0) {
        xe_scale(&t2, x_req / (xmax - xmin), x_req / (xmax - xmin));
    } else {
        xe_scale(&t2, x_req / (xmax - xmin), y_req / (ymax - ymin));
    }
    xe_apply(corners, t, &t2);
}

static int32_t xe_d2fix(double d) {
    return (int32_t)(d * 65536.0 + 0.5);
}

/* The picture of file `name` (page `page` of a PDF, 0 the first, its box `pagebox`) read into `img`, with the file found and the size
 * XeTeX gives it in points: a PDF's page box, a PNG's or JPEG's size (xepic.c). False when it does not read or is a PDF where
 * `pdf_ok` is false (\\XeTeXpicfile reads no PDF: XeTeX's find_pic_file asks for the PDF reader); `img` is to be freed either way. */
static bool xe_picture_read(TexState *s, const char *name, bool pdf_ok, long page, int pagebox, Image *img, char **found, float *w_pt,
                            float *h_pt) {
    uint8_t *data = NULL;
    size_t length = 0;
    memset(img, 0, sizeof *img);
    *found = NULL;
    *w_pt = 0.0f;
    *h_pt = 0.0f;
    if (!find_input_file(s, name, found, &data, &length, false)) {
        return false;
    }
    long wanted_page = page;
    if (wanted_page <= 0) {
        wanted_page = 1;                        /* (XeTeX's page 0 is the first page) */
    }
    bool readable = image_read(s, data, length, (int)wanted_page, pagebox, img);
    if (readable && img->kind == IMG_PDF) {
        *w_pt = (float)(img->box_w * 72.27 / 72.0);
        *h_pt = (float)(img->box_h * 72.27 / 72.0);
        if (!pdf_ok) {
            readable = false;
        }
    } else if (readable) {
        float w_in = 0.0f;
        float h_in = 0.0f;
        readable = xepic_size_inches(data, length, &w_in, &h_in);
        *w_pt = (float)(w_in * 72.27);
        *h_pt = (float)(h_in * 72.27);
    }
    free(data);
    return readable;
}

/* xdvipdfmx's pdf:image: the picture of file `name` (page `page` of a PDF, 0 the first, its crop box) as an image of the writer, and
 * its size in big points as xdvipdfmx takes it (a PDF's crop box, a PNG's or JPEG's pixels times their density). 0 when it does not
 * read (an error is given). `attr` (taken) is added to the image's dictionary. */
long pdf_special_image(TexState *s, const char *name, long page, StrBuf *attr, double *w_bp, double *h_bp) {
    char *found = NULL;
    Image img;
    float w_pt = 0.0f;
    float h_pt = 0.0f;
    bool readable = xe_picture_read(s, name, true, page, 2, &img, &found, &w_pt, &h_pt);
    if (!readable) {
        if (attr) {
            sb_free(s, attr);
        }
        print_err(s, "Unable to load picture or PDF file '");
        print_str(s, name);
        print_char(s, '\'');
        error_end(s);
        free(found);
        image_free(&img);
        return 0;
    }
    if (img.kind == IMG_PDF) {
        *w_bp = img.box_w;
        *h_bp = img.box_h;
    } else {
        *w_bp = (double)w_pt * 72.0 / 72.27;
        *h_bp = (double)h_pt * 72.0 / 72.27;
    }
    PdfItem *item = NULL;
    long num = image_item(s, &img, found, *w_bp * 65536.0 * 72.27 / 72.0, *h_bp * 65536.0 * 72.27 / 72.0, 0.0, false, attr, &item);
    free(found);
    image_free(&img);
    return num;
}

void xetex_picture_command(TexState *s, bool is_pdf) {
    StrBuf *name = sb_new(s);
    scan_file_name(s, name);
    char *cname = xmalloc(name->length + 1);
    memcpy(cname, name->data, name->length);
    cname[name->length] = 0;
    sb_free(s, name);
    long page = 0;
    int pagebox = 2;                            /* (pdfTeX's numbers: 1 media, 2 crop, 3 bleed, 4 trim, 5 art; XeTeX's default crop) */
    if (is_pdf) {
        if (scan_keyword(s, "page")) {
            page = scan_int(s);
        }
        if (scan_keyword(s, "crop")) {
            pagebox = 2;
        } else if (scan_keyword(s, "media")) {
            pagebox = 1;
        } else if (scan_keyword(s, "bleed")) {
            pagebox = 3;
        } else if (scan_keyword(s, "trim")) {
            pagebox = 4;
        } else if (scan_keyword(s, "art")) {
            pagebox = 5;
        }
    }
    char *found = NULL;
    Image img;
    float box_w_pt = 0.0f;
    float box_h_pt = 0.0f;
    bool readable = xe_picture_read(s, cname, is_pdf, page, pagebox, &img, &found, &box_w_pt, &box_h_pt);
    XePoint corners[4];
    corners[0].x = 0.0f;
    corners[0].y = 0.0f;
    corners[1].x = corners[0].x;
    corners[1].y = box_h_pt;
    corners[2].x = box_w_pt;
    corners[2].y = corners[1].y;
    corners[3].x = corners[2].x;
    corners[3].y = corners[0].y;
    double x_req = 0.0;
    double y_req = 0.0;
    XeTransform t;
    xe_scale(&t, 1.0, 1.0);
    for (;;) {
        if (scan_keyword(s, "scaled")) {
            long v = scan_int(s);
            if (x_req == 0.0 && y_req == 0.0) {
                XeTransform t2;
                xe_scale(&t2, (double)v / 1000.0, (double)v / 1000.0);
                xe_apply(corners, &t, &t2);
            }
        } else if (scan_keyword(s, "xscaled")) {
            long v = scan_int(s);
            if (x_req == 0.0 && y_req == 0.0) {
                XeTransform t2;
                xe_scale(&t2, (double)v / 1000.0, 1.0);
                xe_apply(corners, &t, &t2);
            }
        } else if (scan_keyword(s, "yscaled")) {
            long v = scan_int(s);
            if (x_req == 0.0 && y_req == 0.0) {
                XeTransform t2;
                xe_scale(&t2, 1.0, (double)v / 1000.0);
                xe_apply(corners, &t, &t2);
            }
        } else if (scan_keyword(s, "width")) {
            scan_normal_dimen(s);
            if (s->cur_val <= 0) {
                print_err(s, "Improper image size (");
                print_scaled(s, s->cur_val);
                print_str(s, "pt) will be ignored");
                error_end(s);
            } else {
                x_req = (double)s->cur_val / 65536.0;
            }
        } else if (scan_keyword(s, "height")) {
            scan_normal_dimen(s);
            if (s->cur_val <= 0) {
                print_err(s, "Improper image size (");
                print_scaled(s, s->cur_val);
                print_str(s, "pt) will be ignored");
                error_end(s);
            } else {
                y_req = (double)s->cur_val / 65536.0;
            }
        } else if (scan_keyword(s, "rotated")) {
            free(cname);
            free(found);
            image_free(&img);
            tex_unsupported(s, "the rotated option of \\XeTeXpicfile and \\XeTeXpdffile");
            return;
        } else {
            break;
        }
    }
    if (x_req != 0.0 || y_req != 0.0) {
        xe_size_to(corners, &t, x_req, y_req);
    }
    double xmin;
    double xmax;
    double ymin;
    double ymax;
    xe_min_max(corners, &xmin, &xmax, &ymin, &ymax);
    if (!readable) {
        print_err(s, "Unable to load picture or PDF file '");
        print_str(s, cname);
        print_char(s, '\'');
        error_end(s);
        free(cname);
        free(found);
        image_free(&img);
        return;
    }
    int32_t width = xe_d2fix(xmax - xmin);
    int32_t height = xe_d2fix(ymax - ymin);
    PdfItem *item = NULL;
    long num = image_item(s, &img, found, (double)width, (double)height, 0.0, false, NULL, &item);
    free(cname);
    free(found);
    image_free(&img);
    Node *r = node_new(&s->nodes, N_RULE);
    r->subtype = RULE_IMAGE;
    r->a = (int32_t)num;
    r->width = width;
    r->height = height;
    r->depth = 0;
    tail_append(s, r);
}

void pdf_refximage_command(TexState *s) {
    if (dvi_mode(s)) pdf_fatal_error(s, "\\pdfrefximage", "not allowed in DVI mode (\\pdfoutput <= 0)");
    long n = scan_int(s);
    int32_t w = 0;
    int32_t h = 0;
    int32_t d = 0;
    if (!xobject_dims_read(s, n, XOBJ_IMAGE, &w, &h, &d)) {
        pdf_fatal_error(s, "ext1", "cannot find referenced object");
    }
    Node *r = node_new(&s->nodes, N_RULE);
    r->subtype = RULE_IMAGE;
    r->a = (int32_t)n;
    r->width = w; r->height = h; r->depth = d;
    tail_append(s, r);
}

/* Colour stacks inside a form: every stack starts from its initial node, and the current nodes are put back afterwards. */
void pdf_cstack_enter_form(TexState *s, uint32_t *saved) {
    long n = pdf_cstack_total(s);
    for (long i = 0; i < n; ++i) {
        saved[i] = cs_current(s, i);
        psw(s, PS_CSTACK_BASE + 2 * (uint32_t)i + 1, cs_base(s, i));
    }
}

void pdf_cstack_leave_form(TexState *s, const uint32_t *saved) {
    long n = pdf_cstack_total(s);
    for (long i = 0; i < n; ++i) psw(s, PS_CSTACK_BASE + 2 * (uint32_t)i + 1, saved[i]);
}
