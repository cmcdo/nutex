/* POSIX extended regular expressions as pdfTeX's \pdfmatch has them: pdfTeX hands its pattern to the C library's regcomp
 * (REG_EXTENDED, and REG_ICASE for `icase`) and the string to regexec, in the C locale, so the matches are those of the GNU C
 * library's matcher. posixre.c is a matcher of its own that gives the same results: the same syntax (with the GNU operators \w \W
 * \s \S \b \B \< \> \` \'), the same errors, the leftmost longest match and the GNU library's choice of subexpression positions. */
#ifndef NUTEX_TEX_POSIXRE_H
#define NUTEX_TEX_POSIXRE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct PosixRe PosixRe;

typedef enum {
    POSIXRE_OK,
    POSIXRE_ERROR,              /* the pattern is wrong: *message is the C library's message for it */
    POSIXRE_BACKREF,            /* the pattern is right but has a back reference (\1 ... \9), which this matcher does not match */
    POSIXRE_TOO_BIG             /* the pattern, expanded ({m,n} copies what it repeats), has more than POSIXRE_MAX_NODES parts, or
                                   its parentheses nest deeper than POSIXRE_MAX_NEST */
} PosixReStatus;

enum { POSIXRE_MAX_NODES = 1 << 16, POSIXRE_MAX_NEST = 1000 };

/* Compiles the `length` bytes of `pattern` (they end at the first NUL, as a C string would). On POSIXRE_OK, *out is the compiled
 * pattern (posixre_free); otherwise *out is NULL. */
PosixReStatus posixre_compile(const unsigned char *pattern, size_t length, bool icase, PosixRe **out, const char **message);
/* The number of parenthesised subexpressions (regcomp's re_nsub). */
size_t posixre_groups(const PosixRe *re);

typedef enum {
    POSIXRE_MATCH,
    POSIXRE_NO_MATCH,
    POSIXRE_LIMIT               /* the match needs more than POSIXRE_MAX_WORK bytes of tables, or the choice of subexpression
                                   positions goes round in circles (where the C library would never return): nothing was matched */
} PosixReResult;

enum { POSIXRE_MAX_WORK = 64 << 20 };

/* regexec on the `length` bytes of `subject` (up to its first NUL), asked for `nmatch` pairs of offsets. On a match the first
 * min(nmatch, posixre_groups + 1) pairs of start and end offsets are set as regexec sets them: pair 0 the whole match, pair k
 * subexpression k, -1 for one that did not take part (regexec sets the pairs past those to -1). */
PosixReResult posixre_exec(const PosixRe *re, const unsigned char *subject, size_t length, size_t nmatch, long *starts, long *ends);
void posixre_free(PosixRe *re);

#endif
