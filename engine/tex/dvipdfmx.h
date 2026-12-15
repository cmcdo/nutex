/* The specials of a Unicode document, read as xdvipdfmx reads them (dvipdfmx.c); page.c carries them out when the page is shipped. */
#ifndef NUTEX_TEX_DVIPDFMX_H
#define NUTEX_TEX_DVIPDFMX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef enum {
    DV_EMPTY,           /* a special of only spaces, or one xdvipdfmx reads and does nothing with: nothing */
    DV_COLOR_PUSH,      /* color push ⟨colour⟩, pdf:bcolor ⟨colour⟩: `text` the PDF operators of the colour (fill and stroke) */
    DV_COLOR_POP,       /* color pop, pdf:ecolor */
    DV_COLOR_SET,       /* color ⟨colour⟩, pdf:scolor ⟨colour⟩: the top of the stack becomes the colour (`text`) */
    DV_BACKGROUND_NONE, /* background gray 1 (white): no background */
    DV_GSAVE,           /* x:gsave */
    DV_GRESTORE,        /* x:grestore */
    DV_BTRANS,          /* pdf:btrans ⟨transformation⟩: a saved state, then the matrix `m` (with its translation m[4], m[5] in bp) about
                         * the current point */
    DV_ETRANS,          /* pdf:etrans */
    DV_CONCAT,          /* x:scale, x:rotate: the matrix `m` (no translation) at the current point */
    DV_LITERAL,         /* pdf:literal ⟨text⟩: `text` at the current point */
    DV_CODE,            /* pdf:code ⟨text⟩, pdf:literal direct ⟨text⟩: `text` as it is, in the coordinates of the content (pdf:bcontent) */
    DV_CONTENT,         /* pdf:content ⟨text⟩: `text` at the current point, between q and Q */
    DV_BCONTENT,        /* pdf:bcontent: a saved state, and the content's coordinates begin at the current point */
    DV_ECONTENT,        /* pdf:econtent: the state and the coordinates of the pdf:bcontent */
    DV_DEST,            /* pdf:dest (name) [@thispage /XYZ @xpos @ypos null]: `text` the name, `dest_kind` the kind (DEST_*) */
    DV_BANN,            /* pdf:bann <<dict>>: `text` the entries of the dictionary but /Type */
    DV_EANN,            /* pdf:eann */
    DV_ANN,             /* pdf:ann [@name] ⟨dimensions⟩ <<dict>>: an annotation of the box given (`has_width` and the others) at the current
                         * point; `name` its name (empty: none), `text` the dictionary as written */
    DV_OUTLINE,         /* pdf:outline [-] level <<dict>>: `level`, `closed`, `text` the title (bytes), `text2` the action */
    DV_DOCINFO,         /* pdf:docinfo <<dict>>: `text` the entries */
    DV_CATALOG,         /* pdf:docview <<dict>>: `text` the entries */
    DV_ACCEPTED,        /* pdf:majorversion, pdf:minorversion, dvipdfmx:config C and g: nothing NuTeX's file shows (DEVIATIONS.md) */
    DV_PAGESIZE,        /* pdf:pagesize width ⟨dimen⟩ height ⟨dimen⟩: `width_sp` and `height_sp` */
    DV_IMAGE,           /* pdf:image [@name] [bbox a b c d] [clip n] [width w] [height h] [page n] [hide] (file) [<<dict>>]: `name` its name
                         * (empty: none), `text` the file, `text2` the dictionary's entries; the box, width and height in bp */
    DV_OBJ,             /* pdf:obj @name ⟨object⟩: `name`, `text` the object as written */
    DV_PUT,             /* pdf:put @name ⟨objects⟩: `name` (resources, thispage, catalog, docinfo or a named object), `text` the objects as
                         * written */
    DV_CLOSE,           /* pdf:close [@name]: `name` */
    DV_STREAM,          /* pdf:stream @name (data) [<<dict>>]: `name`, `text` the bytes of the data, `text2` the dictionary as written
                         * (empty: none) */
    DV_FSTREAM,         /* pdf:fstream @name (file) [<<dict>>]: `name`, `text` the file's name, `text2` the dictionary as written */
    DV_BXOBJ,           /* pdf:bxobj @name ⟨dimensions⟩: `name`; the form's box from its reference point, in bp, `bbox` */
    DV_EXOBJ,           /* pdf:exobj [<<dict>>]: `text` the dictionary as written (empty: none) */
    DV_UXOBJ,           /* pdf:uxobj @name: `name` */
} DvKind;

typedef struct {
    DvKind kind;
    double m[6];        /* a b c d e f */
    int dest_kind;
    long level;
    bool closed;
    int32_t width_sp;
    int32_t height_sp;
    bool has_bbox;
    double bbox[4];
    bool clip;
    bool hide;
    bool has_width;
    double width_bp;
    bool has_height;
    double height_bp;
    bool has_depth;
    double depth_bp;
    long page;
} DvSpecial;

/* Reads a special. On success fills `out`, and `name`, `text` and `text2` (appended to) as its kind says. On failure (a special NuTeX
 * does not carry out, or one that does not read) returns false with `why` naming it. */
bool dvipdfmx_parse(const uint8_t *t, size_t n, DvSpecial *out, StrBuf *name, StrBuf *text, StrBuf *text2, char *why, size_t why_len);

/* What a reference in the text of a special stands for (dvipdfmx_resolve): `named` gives the object number of a named object (@name,
 * one not defined yet included: it is given one), 0 with `why` set when it cannot. */
typedef struct {
    void *ctx;
    long this_page;     /* @thispage: the object of the page being shipped (0: not on a page, in a form) */
    long page_number;   /* the number of that page (from 1; 0 in a form): @prevpage and @nextpage */
    long (*page_obj)(void *ctx, long page);
    long (*named)(void *ctx, const uint8_t *name, size_t length, char *why, size_t why_len);
} DvRefs;

/* Copies the objects of `in` to `out` with the references xdvipdfmx knows replaced by "N 0 R": @thispage, @prevpage, @nextpage,
 * @page⟨n⟩ and the named objects. A string or a name is copied as it is (an @ in it is a byte of it). Fails, with `why` naming it, on
 * a reference that is not implemented (@xpos, @ypos, @resources and the other objects of the document). */
bool dvipdfmx_resolve(const uint8_t *in, size_t n, StrBuf *out, const DvRefs *refs, char *why, size_t why_len);

/* The text of resolved objects (dvipdfmx_resolve's output, where a reference is "N G R"). */
typedef enum { DVOBJ_DICT, DVOBJ_ARRAY, DVOBJ_REF, DVOBJ_OTHER } DvObjType;
/* The type of the first object of `t`, and where it ends (*end); false when there is no object or it does not read. */
bool dvipdfmx_object(const uint8_t *t, size_t n, DvObjType *type, size_t *end);
/* The dictionary `old` with the entries of the dictionary `add`: an entry of `add` replaces one of `old` with its key when `replace`,
 * else it is left out. To `out`; false when one of them is not a dictionary. */
bool dvipdfmx_dict_merge(const uint8_t *old, size_t old_n, const uint8_t *add, size_t add_n, bool replace, StrBuf *out);
/* The value of the entry `key` (with its slash) of the dictionary `t`: *at and *len; false when there is none. */
bool dvipdfmx_dict_get(const uint8_t *t, size_t n, const char *key, size_t *at, size_t *len);
/* The keys of the dictionary `t` one after the other: the entry after position *pos (0 to begin), its key and value; false at the end
 * or when the dictionary does not read. */
bool dvipdfmx_dict_next(const uint8_t *t, size_t n, size_t *pos, size_t *key_at, size_t *key_len, size_t *val_at, size_t *val_len);
/* The array `old` with the objects of `add` appended. False when `old` is not an array or `add` does not read. */
bool dvipdfmx_array_append(const uint8_t *old, size_t old_n, const uint8_t *add, size_t add_n, StrBuf *out);

#endif
