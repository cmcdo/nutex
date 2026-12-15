/* The output side of the TeX core (M8): what a \shipout leaves behind, and the PDF writer (pdfout.c).
 *
 * A shipped page is an effect of the unit that shipped it, like transcript bytes (record.c). It is kept as a PdfItem: a
 * reference-counted, immutable record made once by ship_out (page.c), flattened from the box tree to the operations the
 * PDF needs (glyphs, rules, literal text) with their positions in scaled points, so that it holds no nodes and does not
 * count against main memory. The record layer stores the item in the body of the unit, undoes it on a rewind (pdf_pop)
 * and applies it again on a replay (pdf_push). The file is written from the list of items alone (pdf_write_file). */
#ifndef NUTEX_TEX_PDFOUT_H
#define NUTEX_TEX_PDFOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "store.h"

struct TexState;

/* The types of a destination (\\pdfdest), PO_DEST's mode */
enum { DEST_XYZ, DEST_FIT, DEST_FITH, DEST_FITV, DEST_FITB, DEST_FITBH, DEST_FITBV, DEST_FITR };

/* PO_LITERAL's mode: 0 at the reference point (the origin moves there and stays), 1 page (as it is, where the origin stands), 2 direct
 * (as it is, inside the text object if there is one), 3 as it is, after which the origin is at the reference point without a move
 * (xdvipdfmx's pdf:econtent, whose Q gives back such a state) */
enum { PO_CHAR, PO_RULE, PO_LITERAL, PO_SAVE, PO_RESTORE, PO_SETMATRIX, PO_SPECIAL,
       PO_REFOBJ,       /* \\pdfrefobj: font = the object number; the object is written with the file */
       PO_ANNOT,        /* an annotation (\\pdfannot, one piece of a link): font = its object number (0 for a piece that continues a link: the writer numbers it), x y the baseline-left corner, w h d the size,
                           m the margin (page.c gives the rectangle as pdfTeX makes it: y its bottom, h its height, d and m 0);
                           mode 0 raw content, 1 link with an action, 2 link with a user action; the text is the content or attr NUL action */
       PO_DEST,         /* \\pdfdest: mode = type (DEST_XYZ ...), code = 1 for a number (font) and 0 for a name (the text); x y the position
                           (the left and top edges), w h d for fitr (page.c: y the bottom, h the height, d 0); m the zoom of xyz */
       PO_REFXFORM,     /* \\pdfrefxform: font = the form's object number, x y the reference point */
       PO_REFXIMAGE     /* \\pdfrefximage: font = the image's object number, x y the left baseline corner, w h d the size, code the
                           image's IMAGE_PROCSET_* | IMAGE_GROUP_* << 4 | IMGOP_* (below) */
};
/* Positions are TeX's cur_h and cur_v of the moment (scaled points from the left and top of the page, \\hoffset and
 * \\voffset included): glyphs and literals at the reference point, a rule by its bottom left corner. */
typedef struct { uint8_t kind, mode; uint16_t code; int32_t font; int32_t x, y, w, h, d, m; uint32_t off, len; } POp;

/* A rectangle of a shipped page that holds material of one source line (cursor sync, roadmap 5.90): `id` the line's id (record.c,
 * rec_sync_id), x its left edge and y the baseline it sits on (sp, as the positions of operations), w its width, h and d the height
 * and depth of the box it lies in. In the order ship_out meets them. */
typedef struct { uint32_t id; int32_t x, y, w, h, d; } PdfSync;

/* an outline of xdvipdfmx's pdf:outline: num is its level (from 1), not a count, and it is closed when OUTLINE_CLOSED is set */
enum { OUTLINE_LEVEL = 4, OUTLINE_CLOSED = 8 };

enum { PI_PAGE, PI_INFO, PI_CATALOG,
       PI_OBJ,          /* \\pdfobj: num = the object number, flags below, attr = the dictionary (streams), res = the contents or the data */
       PI_OUTLINE,      /* \\pdfoutline: num = the count, attr = the title, res = the action ("" = none), flags = what the action is
                         * (1 an action, 2 a user action) and OUTLINE_LEVEL, OUTLINE_CLOSED */
       PI_NAMES,        /* \\pdfnames: text */
       PI_TRAILER,      /* \\pdftrailer: text */
       PI_XFORM,        /* \\pdfxform: num = the object number; ops and text as a page; attr = /Resources and other dictionary entries, bbox below */
       PI_MAP,          /* \\pdfmapfile and \\pdfmapline: text = the lines taken (pdf_map_accept), flags 0 add (+), 1 remove (-), 2 replace (=) */
       PI_XIMAGE,       /* \\pdfximage: num = the object number, see PdfImage in pdfimage.c */
       PI_GLYPHUNI,     /* \\pdfglyphtounicode in a document: text = the glyph name NUL the value NUL */
       PI_FONTATTR      /* \\pdffontattr (flags 0: text = the attributes) and \\pdfnobuiltintounicode (flags 1): num = the font */
};
/* PI_XIMAGE: count[0] the objects copied from a PDF, count[1] count[2] a PDF page's box (thousandths of a bp), count[3] count[4] the
 * offset and length in `text` of its page group's dictionary, count[5] the length of the file name at the start of the label,
 * count[6] the number of the transparency group object of a PNG file with an alpha channel (0 none), count[7] count[8] the offset
 * and length in `text` of the records of the fonts pdfTeX would replace (pdfimport.c, figure_fonts; length 0 for none).
 * The cell PS_IMGWRITTEN_BASE + n of image n (page.c): */
#define IMGW_WRITTEN 1                  /* the image has been written (by a page or form that used it first) */
#define IMGW_GROUPREF_SHIFT 2           /* (30 bits) the object number made for its page group by the first page it gave a /Group */
#define IMGW_GROUPREF_MASK 0x3fffffff
/* The code of a PO_REFXIMAGE operation: the image's IMAGE_PROCSET_* and IMAGE_GROUP_* << 4 (pdfimage.h), and these: */
#define IMGOP_WRITES 0x100              /* the page or form that holds it writes the image (its first use) */
#define IMGOP_GROUP_INLINE 0x200        /* the image's PDF page group is copied into its form (another group came first) */
#define IMGOP_GROUP_OBJECT 0x400        /* the group is written as object num2 of the page or form (else /Group refers to that number) */
enum { OBJF_STREAM = 1, OBJF_IMMEDIATE = 2, OBJF_OPENACTION = 4, OBJF_RAW = 8, OBJF_HASMASK = 16, OBJF_PDF = 32,
       OBJF_DVNULL = 64 };
typedef struct PdfItem {
    uint32_t refs;
    int kind;
    /* PI_PAGE */
    int32_t width, height;      /* the page size (MediaBox) */
    int32_t h_origin, v_origin; /* \\pdfhorigin and \\pdfvorigin */
    int compress, minor;        /* \\pdfcompresslevel and \\pdfminorversion when the page was shipped */
    long count[10];             /* \\count0 to \\count9 */
    uint32_t attr_off, attr_len;      /* \\pdfpageattr and \\pdfpageresources when the page was shipped, as text in `text` */
    uint32_t res_off, res_len;
    int digits;                 /* \\pdfdecimaldigits */
    long num2;                  /* PI_PAGE, PI_XFORM: the object number of its page group (pdfTeX's pdf_page_group_val), 0 for none */
    long num;                   /* PI_OBJ, PI_XFORM, PI_XIMAGE: the object number; PI_OUTLINE: the count */
    uint32_t flags;
    int32_t bbox[4];            /* PI_XFORM: width, height, depth, and the page number of the document it is shipped in for the others */
    uint32_t lab_off, lab_len;  /* PI_XIMAGE: what the log says about the image when it is written */
    uint8_t *blob;              /* PI_XIMAGE: the bytes of the image object's stream (already filtered), blob_len of them; the dictionary is in attr */
    size_t blob_len;
    POp *ops;                   /* mutable until shipped; afterwards, full exceptions if packed */
    struct PackedOp { int32_t x; uint16_t row, code; } *packed;
    struct GlyphRow { int32_t font, y; } *rows;
    size_t nfull, nrows;
    size_t nops, cap;
    /* all kinds: PI_INFO and PI_CATALOG keep their text here, a page its literal strings */
    uint8_t *text;
    size_t ntext, tcap;
    /* derived data for the writer's cache (immutable once shipped) */
    uint64_t hash;
    bool hashed, fonts_known;
    /* derived (pdfout.c, item_ref_ops): the positions in `ops` of the operations that are not marks on the page (PO_REFOBJ and the
     * kinds after it), in order; valid while ref_ops_of == nops + 1 */
    uint32_t *ref_ops;
    size_t nref_ops, ref_ops_of;
    size_t nobj_refs;           /* derived with ref_ops: how many of them refer to an object (PO_REFOBJ, PO_REFXFORM, PO_REFXIMAGE) */
    int32_t *fonts;             /* the fonts used by the page, in order of first use */
    uint8_t *font_chars;        /* derived with `fonts`: for each of them 32 bytes, a bit for every character code the page shows in it */
    uint64_t *font_glyphs;      /* derived with `fonts`: the codes from 256 up the page shows (glyph ids of native fonts), each the
                                 * index in `fonts` times 65536 plus the code, in increasing order */
    size_t nfont_glyphs;
    size_t nfonts;
    /* derived (pdfout.c, item_names): a page's destinations and the names its links go to, with what the writer needs of each;
     * valid while names_of == nops + 1 */
    struct PdfItemNames *names;
    size_t names_of;
    /* far (5.87): a shipped page far from the author keeps its operations in the far store (store.h) and not in RAM. Its glyphs
     * (packed, rows) are gone; its other operations stay in `ops` (nfull of them), `full_pos` holding the position of each among all
     * nops, so that what refers to objects, destinations and links is found without the glyphs. The hash, fonts and the rest of the
     * item stay. pdf_item_need puts the glyphs back; reading a glyph of a far item (PDF_OP) is an internal error. */
    bool far;
    uint32_t *full_pos;
    int32_t far_font_limit;     /* one more than the largest font its characters use (a record that names another is refused) */
    StoreRef far_ref;           /* the record of all its operations, once written (kept while the item lives: it never changes) */
    struct PdfItem *far_next, *far_prev;    /* the items with a record (pdf_far_compact, the census) */
    /* PI_PAGE: where the material of each source line is (5.90), part of what the page is (pdf_item_equal) and never far */
    PdfSync *sync;
    size_t nsync;
    /* PI_PAGE: the line and column of each glyph (5.91), part of what the page is and never far. The page's PO_CHAR operations, in
     * order, have 2 bits each in gcodes (ngcodes of them, the first in the low bits of byte 0): with the glyph before it on the page,
     * GCODE_NEXT the same line and its column word plus 1, GCODE_SPACE plus 2, GCODE_SAME the same line and column word, GCODE_OTHER
     * the next pair (line id, column word) of gx (ngx pairs). A line id of 0 is no line; column words as sync.c has them. A page with
     * no glyph of a line has none (NULL, 0). */
    uint8_t *gcodes;
    size_t ngcodes;
    uint32_t *gx;
    size_t ngx;
} PdfItem;
enum { GCODE_NEXT = 0, GCODE_SPACE = 1, GCODE_SAME = 2, GCODE_OTHER = 3 };
/* The code of a glyph of line `id` and column word `col` after one of (last_id, last_col) (`after`: there is one before it). */
static inline uint32_t pdf_gcode_of(bool after, uint32_t last_id, uint32_t last_col, uint32_t id, uint32_t col) {
    if (!after || id != last_id) {
        return GCODE_OTHER;
    }
    if (col == last_col) {
        return GCODE_SAME;
    }
    if (last_col == UINT32_MAX || col == UINT32_MAX || ((col ^ last_col) & 0x80000000u) != 0) {
        return GCODE_OTHER;
    }
    if (col == last_col + 1) {
        return GCODE_NEXT;
    }
    if (col == last_col + 2) {
        return GCODE_SPACE;
    }
    return GCODE_OTHER;
}
/* The column word of a glyph coded `code` after one of column word `last_col`. */
static inline uint32_t pdf_gcode_col(uint32_t code, uint32_t last_col) {
    if (code == GCODE_NEXT) {
        return last_col + 1;
    }
    if (code == GCODE_SPACE) {
        return last_col + 2;
    }
    return last_col;
}
void pdf_item_trim_gcodes(PdfItem *it, bool keep);   /* the glyph codes made by ship_out trimmed to their size, or dropped (no line) */

/* A row supplies the font and baseline shared by consecutive glyphs. The escape row
 * indexes a complete operation instead. Random access (preview and PDF references)
 * takes constant time, without a shared decoding buffer. */
const POp *pdf_op_far(const PdfItem *it, size_t i);
static inline const POp *pdf_op_read(const PdfItem *it, size_t i, POp *scratch) {
    if (!it->packed) {
        if (it->far) {
            return pdf_op_far(it, i);
        }
        return &it->ops[i];
    }
    struct PackedOp p = it->packed[i];
    if (p.row == UINT16_MAX) {
        return &it->ops[p.x];
    }
    struct GlyphRow row = it->rows[p.row];
    *scratch = (POp){.kind = PO_CHAR, .code = p.code, .font = row.font, .x = p.x, .y = row.y};
    return scratch;
}
#define PDF_OP(it, i) pdf_op_read((it), (i), &(POp){0})
/* A page of fewer operations stays unpacked (and never goes far). Eight: a packed glyph is 8 bytes against a POp's 40 or more, and the
 * small pages of the fuzzers are packed and made far as a book's are (5.87). */
enum { PDF_PACK_MIN_OPS = 8 };
void pdf_item_pack(PdfItem *it);
/* Far pages (5.87). pdf_item_need: the item's glyphs are in RAM again (read from the store, checked against what stayed: the count,
 * the other operations and the hash); false (said, and the store is broken: store_broken) when the record cannot be read or is not
 * the item's. pdf_item_spill: a shipped page whose facts the writer knows (hash, fonts, references) leaves its glyphs to the store;
 * false when it is not such a page or the store cannot take it. pdf_far_slice: spills the pages of the document's list from index
 * `from` whose page number `hot` refuses, until `budget_ms` has passed; returns the index to go on from (count: done).
 * pdf_far_move: during a compaction of the store's own file (store_compaction_begin), the records of the items with one moved to the
 * new file; false when the store is broken. Implemented with the codec of session.c: pdf_far_encode, pdf_far_decode. */
void pdf_item_set_sync(PdfItem *it, PdfSync *sync, size_t n);     /* takes `sync` (malloc'd), trimmed to n */
bool pdf_item_need(PdfItem *it);
bool pdf_item_spill(PdfItem *it);
size_t pdf_far_slice(struct TexState *s, size_t from, bool (*hot)(const void *context, long page), const void *context, double budget_ms);
bool pdf_far_move(void);
typedef struct { size_t items, far; } PdfFarStats;
PdfFarStats pdf_far_stats(void);
uint8_t *pdf_far_encode(const PdfItem *it, size_t *length);
bool pdf_far_decode(const uint8_t *data, size_t length, POp *ops, size_t nops, size_t nfonts, size_t ntext);
/* (session.c, loading a far item: puts it on the list of items with a record) */
void pdf_far_register(PdfItem *it);

/* The kinds of stream the writer deflates, counted apart in the statistics: page contents, font programs, ToUnicode CMaps,
 * forms (\\pdfxform), stream objects (\\pdfobj stream) and images (their streams and soft masks). */
typedef enum {
    PDF_STREAM_PAGE,
    PDF_STREAM_FONT,
    PDF_STREAM_CMAP,
    PDF_STREAM_FORM,
    PDF_STREAM_OBJECT,
    PDF_STREAM_IMAGE,
    PDF_STREAM_KINDS
} PdfStreamKind;
typedef struct {
    long deflated;              /* streams of the kind deflated for the file (or tried: one zlib fails on is written as it is) */
    size_t bytes;               /* their plain bytes */
    double ms;                  /* the time spent deflating them (summed over the threads that deflated them) */
    long reused;                /* streams whose deflated bytes came from the stream memo (forms, stream objects, images) */
} PdfStreamStats;

/* What the last pdf_write_file did (the commit step of a build). */
typedef struct {
    long pages_serialised, pages_reused, fonts_serialised, fonts_reused;
    size_t bytes;
    double ms_serialise, ms_compress, ms_write, ms_rename;
    PdfStreamStats streams[PDF_STREAM_KINDS];
    /* the stream memo after the file was written: entries and the bytes they hold, its budget, the entries evicted and the
     * deflated streams not kept (too large, or no room without evicting a stream of this file) while writing it */
    long memo_entries, memo_evicted, memo_refused;
    size_t memo_bytes, memo_budget;
    /* the input of the /ID and the part of it hashed for this file (the rest continued from a state kept from the last file) */
    size_t id_bytes, id_hashed;
    /* page dictionaries with their annotations: copied from the last file, and made */
    long spans_reused, spans_made;
} PdfStats;
void pdf_last_stats(const struct TexState *s, PdfStats *out);
/* Stops the writer's threads and waits for them to end; the next parallel work starts them again. Before a fork (solo.c). */
void pdf_threads_stop(void);

PdfItem *pdf_item_new(int kind);
PdfItem *pdf_item_retain(PdfItem *item);
void pdf_item_release(PdfItem *item);
bool pdf_item_equal(const PdfItem *a, const PdfItem *b);
POp *pdf_item_op(PdfItem *item);                                            /* appends a zeroed operation */
uint32_t pdf_item_text(PdfItem *item, const uint8_t *bytes, size_t length); /* appends text, returns its offset */

void pdf_warn(struct TexState *s, bool prepend_nl, const char *where, const char *text_before, const char *esc_name, const char *text_after);
void pdf_fatal_error(struct TexState *s, const char *where, const char *text);   /* a fatal error; where is "\\pdfliteral" or "setup" */

/* The list of shipped items (page.c's ship_out pushes; the recorder pushes and pops on replay and rewind). */
void pdf_push(struct TexState *s, PdfItem *item);                           /* takes a reference */
void pdf_pop(struct TexState *s);
void pdf_ship(struct TexState *s, PdfItem *item);                          /* a shipout: records the effect (record.c), then pdf_push */
size_t pdf_page_count(const struct TexState *s);
PdfItem *const *pdf_items(const struct TexState *s, size_t *count);   /* the shipped items, in order (a saved session, 5.44) */
/* Checks, at \\shipout, that every font in the item can be embedded: tex_unsupported otherwise. */
void pdf_map_begin(struct TexState *s, bool flush_default);                /* pdftex.map read (or never to be) before a map item */
void pdf_map_missing(struct TexState *s, const char *name);                /* "cannot open font map file" */
void pdf_map_accept(struct TexState *s, PdfItem *item, int mode, const char *path, const uint8_t *text, size_t length);
void pdf_announce_map(struct TexState *s);                               /* "{path of pdftex.map}" in the log, with the first page */
void pdf_font_first_use(struct TexState *s, long font);
void pdf_font_check(struct TexState *s, long font);
long pdf_pk_dpi(struct TexState *s, long font);
bool pdf_font_pk(struct TexState *s, long font, long dpi, const uint8_t **data, size_t *length);
long pdf_fixed_pk_resolution(struct TexState *s);
/* Writes the PDF (a temporary file, then a rename). Returns false when the file could not be written. */
bool pdf_write_file(struct TexState *s, const char *path, size_t *bytes);
/* The pages a `nutex serve` client shows (docs/nutex.md, "The serve protocol"; roadmap 5.67). pdf_view_open (before the first build of
 * `nutex serve`) makes the view of the document whose PDF is `pdf_path`; pdf_view_set names the pages shown (0 and 0: none; false, with
 * the reason in `error`, for a range it refuses); pdf_view_build_begin and pdf_view_build_end go around a build, the second printing
 * the line "pages keep=K pdf=P" on stdout when pages are shown; pdf_view_run(true) and (false) go around the execution of every pass
 * (record.c), while which a page of the range that is shipped and differs from what the client has is written to its own file and
 * named on stdout ("page n=N pass=K file=PATH"); pdf_view_close removes the page files and the view. Nothing of it is read by the
 * engine, and the document's own file does not depend on it. With `glyphs` (`view FIRST LAST glyphs`), a page is sent as a glyph
 * page (glyphs.c: "glyphs n=N pass=K file=PATH", after the "font" lines of fonts not announced yet) unless it holds what that
 * cannot express, when its PDF is sent as without. Lazy builds (roadmap 5.84): pdf_view_set may be called while a build is paused or
 * finishing, and pdf_view_sync then sends the pages of the new range shipped so far that differ from what the client has;
 * pdf_view_build_end with `discarded` (a paused build the client's next request discarded) prints nothing, and the next build carries
 * on from the pages the client was sent; pdf_view_first and pdf_view_last are the first and last pages shown (0: none). */
void pdf_view_open(const char *pdf_path);
bool pdf_view_set(long first, long last, bool glyphs, char *error, size_t error_cap);
void pdf_view_build_begin(void);
void pdf_view_run(bool live);
void pdf_view_build_end(const char *pdf_path, bool discarded);
void pdf_view_sync(struct TexState *s);
long pdf_view_first(void);
long pdf_view_last(void);
/* The items the PDF on disk was last written from by this process (cursor sync, 5.90); NULL when that is not known. */
PdfItem *const *pdf_view_disk_items(size_t *count);
void pdf_view_close(void);
/* A repack (5.87) lets the state go and loads an equal one, with the same font numbers. pdf_view_disk_is says whether the view's record
 * of the PDF on disk is the list of s's items (then the PDF on disk was written from them), and pdf_view_disk_adopt makes the loaded
 * state's items that record. Otherwise (the last build had an error: the PDF on disk is an earlier build's) pdf_view_disk_carry keeps
 * the record, its items retained, when s goes, and pdf_view_disk_carried gives it to the loaded state. */
/* (pdfout.c, "the cache across a repack") The writer's cache taken from the state that goes (it is not freed with it), and what a
 * saved session does not keep of it given to the loaded state's cache; the rest is freed. */
struct PdfCache *pdf_cache_take(struct TexState *s);
void pdf_cache_carry_over(struct TexState *s, struct PdfCache *old);
bool pdf_view_disk_is(const struct TexState *s);
void pdf_view_disk_adopt(struct TexState *s);
void pdf_view_disk_carry(const struct TexState *s);
void pdf_view_disk_carried(struct TexState *s);
/* The glyph output of `nutex serve` (glyphs.c; docs/nutex.md "Glyph pages"; roadmap 5.75). pdf_page_places makes a page's content stream
 * as the writer does and tells `sink` where each glyph and rule lands in it: a glyph at the viewer's pen (pdfTeX's rounding, 5.73)
 * in sp from the page's lower left corner, in the font it is written as (`font`, font_root), at the size Tf stands for and with
 * the expansion ratio of its text matrix; a rule at its lower left corner in bp as written, with its size in bp before rounding.
 * `op` is the index of the operation in page->ops. pdf_page_box_sp is a length of the /MediaBox as written, in sp.
 * pdf_font_outline_source gives what the writer embeds for a font. */
typedef struct PdfPlaceSink {
    void *arg;
    void (*glyph)(void *arg, size_t op, long font, int code, int64_t x_sp, int64_t y_sp, int64_t size_sp, int ratio);
    void (*rule)(void *arg, size_t op, double x_bp, double y_bp, double w_bp, double h_bp);
} PdfPlaceSink;
void pdf_page_places(struct TexState *s, const PdfItem *page, const PdfPlaceSink *sink);
int64_t pdf_page_box_sp(const PdfItem *page, int32_t length_sp);
typedef struct {
    const char *tfm;                /* the TFM name of the font written */
    const char *why;                /* when it cannot be embedded: why */
    const uint8_t *program;         /* the .pfb (owned by the writer's state) */
    size_t program_len;
    const char *file_name;          /* the .pfb's name */
    const char *names[256];         /* the glyph of each code (NULL: none, or .notdef) */
    double slant, extend;           /* SlantFont and ExtendFont of the map line (0 and 1 when none) */
} PdfOutlineSource;
bool pdf_font_outline_source(struct TexState *s, long font, PdfOutlineSource *out);
int pdf_ximage_flags(struct TexState *s, long n);   /* (pdfext.c) image n's IMAGE_PROCSET_* | IMAGE_GROUP_* << 4, from its cells; 0 for none */
bool pdf_ximage_pdfbox(struct TexState *s, long n, int32_t *w, int32_t *h);
void pdf_image_large_interlaced_warning(struct TexState *s, const char *file, size_t file_len);   /* (pdfext.c) as pdfTeX writes such a PNG */   /* (pdfext.c) the box of a PDF page image n, read from its cells */
const char *pdf_ximage_label(struct TexState *s, long n, size_t *len, size_t *file_len);   /* file_len: the file name's part of it */
const char *pdf_obj_text(struct TexState *s, long n, size_t *len);
void pdf_report_end_of_job(struct TexState *s);    /* the warnings and the list of font files of the end of a job */
void pdf_free(struct TexState *s);

/* The writer's cache in a saved session (5.47): its entries read out, and put back (copied; the put functions refuse an entry whose
 * parts do not fit together). Pointers in the read-out entries are the cache's own. */
typedef struct {
    PdfItem *item;
    const int32_t *fid;
    const int *fnum;
    size_t nf;
    const uint8_t *body;
    size_t len;
    uint8_t digest[16];
} PdfCachedPage;
typedef struct {
    PdfItem *item;
    int level;
    long num, num2, count0;
    const uint8_t *body;
    size_t len;
    uint8_t digest[16];
    size_t nobj;
    size_t objnum[2];
    const size_t *pdf_off;          /* an included PDF page: nobj offsets (count0 + 1), else NULL */
    size_t off[2];
} PdfCachedImage;
typedef struct {
    const char *tfm;
    int level;
    long tfont;
    size_t obj, desc_obj, tu_obj;
    bool owner, subset;
    bool all_glyphs;
    char tag[7];                    /* T1_TAG_LENGTH + 1 */
    uint8_t chars[32], enc_chars[32];
    const uint8_t *names;
    size_t names_length;
    const uint8_t *attr;            /* the \\pdffontattr text at the end of its dictionary (NULL for none) */
    size_t attr_length;
    const uint8_t *body;
    size_t len;
    uint8_t digest[16];
    size_t offs[3];
} PdfCachedFont;
/* An entry of the stream memo: the plain bytes and the level they were deflated at (the whole identity of the deflated bytes, with
 * the zlib of the engine and its chunking, pdf_stream_memo_encoder), the kind that made it, and when it was last used. */
typedef struct {
    PdfStreamKind kind;
    int level;
    const uint8_t *plain;
    size_t plain_length;
    const uint8_t *packed;
    size_t packed_length;
    uint64_t last_use;
} PdfCachedStream;
size_t pdf_cached_pages(const struct TexState *s);
void pdf_cached_page(const struct TexState *s, size_t i, PdfCachedPage *out);
void pdf_cache_put_page(struct TexState *s, const PdfCachedPage *in);
size_t pdf_cached_images(const struct TexState *s);
void pdf_cached_image(const struct TexState *s, size_t i, PdfCachedImage *out);
bool pdf_cache_put_image(struct TexState *s, const PdfCachedImage *in);
size_t pdf_cached_fonts(const struct TexState *s);
void pdf_cached_font(const struct TexState *s, size_t i, PdfCachedFont *out);
bool pdf_cache_put_font(struct TexState *s, const PdfCachedFont *in);
size_t pdf_cached_streams(const struct TexState *s);
void pdf_cached_stream(const struct TexState *s, size_t i, PdfCachedStream *out);
bool pdf_cache_put_stream(struct TexState *s, const PdfCachedStream *in);
/* What the deflated bytes of the memo depend on besides the plain bytes and the level: the zlib version and the chunk size. */
void pdf_stream_memo_encoder(char *out, size_t cap);

#endif
