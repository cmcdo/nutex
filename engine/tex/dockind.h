/* The kind of a document (docs/nutex.md, "Unicode documents and OpenType fonts"; docs/tex-core-roadmap.md 5.92): a Unicode document
 * (the LaTeX format made from xelatex.ini, 21-bit characters, UTF-8 input, XeTeX's primitives) or an 8-bit document (the pdflatex
 * format, exactly pdfTeX). It is decided from the main file before a format is loaded, and again before every build of `nutex serve` and
 * `nutex watch` (core.c), so that an edit of the preamble that changes it gives a cold build with the other format. */
#ifndef NUTEX_TEX_DOCKIND_H
#define NUTEX_TEX_DOCKIND_H

#include <stdbool.h>
#include <stdint.h>

/* Whether `input` (the main file, as the build reads it: the client's buffer if it is buffered, else the disk's) is a Unicode
 * document. A magic comment among the comment lines that begin the file decides first: "% !TEX program = xelatex" (or xetex) gives
 * true, "pdflatex" (or pdftex) false. Then arXiv's 00README.json (or 00README.yaml, 00README) beside the main file decides by the
 * compiler it names, in the same way ("latex" too is 8-bit). Otherwise, with `latex` (the run loads the LaTeX format), it is true
 * when the preamble has a \documentclass and loads a package or class of dockind.c's table; without `latex` (an INITEX run) it is
 * false. A file that cannot be read is an 8-bit document: the build reports it. *forced: the magic comment or the 00README decided
 * (then no package file found at run time changes the kind). */
bool doc_kind_unicode(const char *input, bool latex, bool *forced);

/* Whether `path` names the file of a package or class of the table (NAME.sty or NAME.cls, in any directory): an 8-bit build that
 * opens one gives way to a Unicode build (files.c, start_input). */
bool doc_kind_listed_file(const char *path);

/* What a Unicode kind found at run time depends on: the preamble as doc_kind_unicode scans it (each file to where the scan stops),
 * and the .sty and .cls files of the working directory. While it is the same, the kind stays Unicode (core.c). */
uint64_t doc_kind_fingerprint(const char *input);

#endif
