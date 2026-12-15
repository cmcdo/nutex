/* A fork from a process that has one thread (solo.c). */
#ifndef NUTEX_TEX_SOLO_H
#define NUTEX_TEX_SOLO_H

#include <stddef.h>
#include <sys/types.h>

/* fork(), once every other thread of the process has ended: the writer's (pdf_threads_stop) and the downloads' (texlive_threads_stop)
 * are stopped and joined, and /proc/self/task must then list the calling thread alone. Returns as fork does (the child's pid, or 0
 * in the child); -1 with the reason in `why` when another thread still runs, or fork failed. Every fork of the engine goes
 * through here. */
pid_t solo_fork(char *why, size_t why_size);

#endif
