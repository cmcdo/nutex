/* Subsets of Type 1 font programs (.pfb), made the way pdfTeX's writet1.c makes them (docs/tex-core-roadmap.md, 5.23).
 *
 * A subset keeps the glyphs a document uses, the glyphs those reach through `seac`, `.notdef`, and the subroutines their
 * charstrings call. The clear-text part is rewritten line by line (its /Encoding names only the glyphs used), the eexec part
 * is decrypted, cut down, and encrypted again. The font file is untrusted input: every length and index in it is checked, and
 * a font that does not parse is an error naming the file, never a read out of bounds. */
#ifndef NUTEX_TEX_T1SUBSET_H
#define NUTEX_TEX_T1SUBSET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { T1_ERROR_MAX = 320, T1_TAG_LENGTH = 6 };

typedef struct {
    const char *file_name;          /* the .pfb, for the messages */
    const char *ps_name;            /* the name in /FontName, without the subset tag */
    char tag[T1_TAG_LENGTH + 1];    /* the subset tag: the name becomes TAG+ps_name */
    bool has_matrix;                /* the map line has SlantFont or ExtendFont: /FontMatrix is written anew */
    double slant, extend;
    const char *const *glyphs;      /* the names of the glyphs the document uses: sorted, each once, no .notdef */
    size_t glyph_count;
    bool all_glyphs;                /* every charstring and subroutine is kept (an included figure's font without a /CharSet) */
} T1Request;

typedef struct {
    uint8_t *data;                  /* the clear-text part followed by the encrypted part; allocated, the caller frees it */
    size_t length;
    size_t length1, length2, length3;
    /* the names of /CharSet: the glyphs asked for and those a `seac` of one of them names (pdfTeX lists those too, while its
     * tag is made from the glyphs asked for alone), in strcmp order, each once, each ended by a NUL; allocated, the caller frees it */
    char *charset;
    size_t charset_count;
} T1Subset;

/* The glyph name that the font program's own /Encoding gives each character code; names[c] is NULL for codes without a glyph.
 * The names are allocated: the caller frees each of the 256 entries. */
bool t1_builtin_encoding(const uint8_t *pfb, size_t pfb_length, const char *file_name, char *names[256], char *error, size_t error_cap);

/* The subset: false with a message in `error` when the font cannot be read. */
bool t1_subset(const uint8_t *pfb, size_t pfb_length, const T1Request *request, T1Subset *out, char *error, size_t error_cap);

/* The six letters pdfTeX gives a subset: an MD5 of the sorted glyph names, the font's name and the number of earlier tries
 * (`attempt`, raised when two fonts of a file get the same tag). */
void t1_subset_tag(const char *const *glyphs, size_t glyph_count, const char *ps_name, int attempt, char tag[T1_TAG_LENGTH + 1]);

/* A font program read for its outlines (t1outline.c; docs/tex-core-roadmap.md 5.75): the charstrings decrypted, without their
 * /lenIV bytes. A subroutine the font does not define has code NULL. */
typedef struct {
    const char *name;               /* a glyph's name (allocated); NULL for a subroutine */
    uint8_t *code;
    size_t length;
} T1Charstring;

typedef struct {
    T1Charstring *glyphs;           /* sorted by name (strcmp) */
    size_t glyph_count;
    T1Charstring *subrs;            /* by number */
    size_t subr_count;
    double matrix[6];               /* /FontMatrix of the clear-text part ([0.001 0 0 0.001 0 0] when it has none) */
} T1Program;

bool t1_program_read(const uint8_t *pfb, size_t pfb_length, const char *file_name, T1Program *out, char *error, size_t error_cap);
const T1Charstring *t1_program_glyph(const T1Program *program, const char *name);     /* NULL when the font has no such glyph */
void t1_program_free(T1Program *program);
/* The glyph name of a code of Adobe's standard encoding (what `seac` names), or NULL. */
const char *t1_standard_glyph_name(int code);

#endif
