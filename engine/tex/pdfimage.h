/* Images (pdfimage.c, pdfimport.c): what \pdfximage reads from a file. */
#ifndef NUTEX_TEX_PDFIMAGE_H
#define NUTEX_TEX_PDFIMAGE_H

#include "tex.h"

enum { IMG_PNG = 1, IMG_JPEG, IMG_PDF };
enum { IMAGE_PROCSET_B = 1, IMAGE_PROCSET_C = 2, IMAGE_PROCSET_I = 4 };
enum { IMAGE_GROUP_NONE = 0, IMAGE_GROUP_PDF = 1, IMAGE_GROUP_PNG = 2 };
enum { IMAGE_COPIED_STREAM = 1, IMAGE_COPIED_FONT = 2 };
/* the bit of an image's flags (beside its IMAGE_PROCSET_ bits and its group << 4) that says pdfTeX warns when it writes it: an
 * interlaced PNG of 10240000 bytes or more (writepng.c: the height times libpng's bytes of a row) */
enum { IMAGE_FLAG_LARGE_INTERLACED = 8 };
#define IMAGE_LARGE_INTERLACED_BYTES 10240000

typedef struct {
    int kind;
    int px_w, px_h;             /* pixels (a PDF page: the size of its box in bp, rounded up) */
    double box_w, box_h;        /* a PDF page: the size of the page box in bp, as a single-precision float */
    long xres, yres;            /* dots per inch from the file, 0 when it has none */
    int colordepth;
    int pages;                  /* a PDF: the number of pages */
    StrBuf dict;                /* the entries of the image dictionary, without /Length */
    uint8_t *data; size_t len;  /* the stream */
    bool raw;                   /* the stream is not filtered: the writer deflates it */
    bool copied;                /* a PNG whose IDAT data was kept ("PNG copy" in the log) */
    StrBuf mask_dict;           /* a soft mask: its dictionary and stream */
    uint8_t *mask_data; size_t mask_len;
    StrBuf extra;               /* a PDF: objects copied under local numbers, as  u32 length, bytes ... (see pdfimport.c) */
    size_t nextra;
    bool allow_16bit;           /* the document's PDF version lets a 16 bit PNG be copied */
    bool allow_group;           /* the document's PDF version (1.4 or later) gives a PNG with an alpha channel a transparency group */
    int procset;                /* IMAGE_PROCSET_B, _C and _I: what /ProcSet of a page or form that shows the image names (pdfTeX's img_color) */
    int group;                  /* IMAGE_GROUP_NONE, _PDF (the page's /Group, its value in group_text) or _PNG (pdfTeX's transparency group) */
    StrBuf figure_fonts;        /* a PDF page: the fonts pdfTeX would replace by its own (pdfimport.c, copyFont) */
    StrBuf group_text;          /* a PDF page's /Group value, with the markers of its references (pdfimport.c) */
    int minor;                  /* the document's PDF version (fixed before an image is read) */
    bool large_interlaced;      /* an interlaced PNG pdfTeX warns of when it writes it (IMAGE_FLAG_LARGE_INTERLACED) */
    /* what pdfTeX's writing of the image takes of its object numbers (pdfext.c, "object numbers") besides the objects it copies from
     * a PDF (pdf_objects): the numbers, and of them the dictionaries of compression level 2 and of level 1, which go into object streams
     * (a PNG's palette and soft mask) */
    long write_numbers, write_level2, write_level1;
    bool group_ref;             /* a PDF page whose /Group is a reference (copied as it is, the group is an object of its own) */
    bool png_needs_group;       /* a PNG written with a soft mask: pdfTeX writes its transparency group then, once */
    StrBuf font_keys;           /* a PDF: the font descriptors of its fonts that the map replaces: "file slant extend", a line each */
    /* a PDF: the objects of the file pdfTeX copies when it writes the page, in the order it finds them, each (number << 2) |
     * IMAGE_COPIED_STREAM | IMAGE_COPIED_FONT (a font the map replaces: its key is the next line of font_keys); pdfTeX copies an
     * object once for the images of one file it writes while it keeps the file open (pdfext.c, "files of PDF images") */
    uint32_t *pdf_objects;
    size_t npdf_objects, pdf_objects_cap;
    long group_obj;             /* a PDF page whose /Group is a reference: the number of that object in the file */
    char label[256];            /* what the log says after the file name */
    char error[256];
} Image;

void image_free(Image *img);
bool image_read(TexState *s, const uint8_t *file, size_t n, int page, int pagebox, Image *img);
bool pdf_import(TexState *s, const uint8_t *file, size_t n, int page, int pagebox, Image *img);

#endif
