#ifndef NUTEX_TEX_CORE_H
#define NUTEX_TEX_CORE_H

#include <stdbool.h>

/* What main.c calls. tex_core_options sets what the run needs beyond its arguments (a format to load or to dump, --watch,
 * --draft, --shell-escape, whether a saved session is used (-1: the default, 0: no, 1: yes) and how to wait for a change); tex_core_run returns the exit status of the process. */
void tex_core_options(const char *fmt, const char *dump, bool watch, bool draft, bool shell_escape, int session, int (*watch_open)(const char *),
                      void (*watch_wait)(int));
int tex_core_run(const char *input, const char *log_path, bool ini, bool etex, bool census,
                 const char *jobname, const char *output_dir, bool serve, bool stats, const char *pdf_path);

#endif
