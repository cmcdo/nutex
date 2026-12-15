/* Running one shell command of a document in a sandbox that records what it read and keeps what it wrote (shellrun.c).
 *
 * The command (`/bin/sh -c COMMAND`, as pdfTeX's system() runs it) runs in new user, mount and process namespaces. The working
 * directory is covered by an overlay whose lower layer is the directory itself and whose upper layer lives in a private tmpfs: the
 * command sees the directory as the build sees it (the placements: files the build wrote or removed that are not on disk yet), and
 * everything it writes there lands in the upper layer, which the caller reads back afterwards (the run's `upper`). Nothing it writes
 * in the working directory reaches the disk. A seccomp filter stops the command, and every process it starts, at each system call
 * that names a path, lists a directory or opens a socket; the tracer (the calling thread) notes the path (`probes`) and whether the
 * command did something that cannot be tracked (`untracked`): a socket, a write outside the working directory that outlives the
 * command, a 32-bit system call. The process namespace ends every process of the command when its shell ends, and when NuTeX ends.
 *
 * Linux only. What the system does not allow (no user namespaces, no overlay over the directory) is reported in `error`. */
#ifndef NUTEX_TEX_SHELLRUN_H
#define NUTEX_TEX_SHELLRUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SHELLRUN_PROBES_MAX = 65536,            /* distinct paths a command may look at before it is taken as untracked */
    SHELLRUN_UPPER_MAX = 65536,             /* entries of the upper layer read back */
};
#define SHELLRUN_UPPER_BYTES_MAX ((size_t)1 << 32)      /* bytes of the files read back from the upper layer */
#define SHELLRUN_OUTPUT_MAX ((size_t)1 << 30)           /* bytes of a command's standard output kept (a pipe's, `capture`) */

/* What the build has in the working directory that the disk does not: put into the upper layer before the command starts. */
typedef enum {
    PLACE_FILE,                             /* a file with these bytes */
    PLACE_WHITEOUT,                         /* no file (the build removed it) */
    PLACE_DIR                               /* a directory (the build made it) */
} PlaceKind;

typedef struct {
    const char *path;                       /* relative to the working directory, normal (no empty, "." or ".." part) */
    PlaceKind kind;
    const uint8_t *data;
    size_t length;
} Placement;

/* How a command looked at a path. */
typedef enum {
    PROBE_CONTENT,                          /* opened it to read, ran it, or wrote into it without truncating it: its bytes */
    PROBE_META,                             /* looked at what it is (stat, access, readlink, a write that truncates, a removal) */
    PROBE_LIST                              /* listed the directory */
} ProbeKind;

typedef struct {
    ProbeKind kind;
    char *path;                             /* absolute, lexically normal */
} Probe;

/* An entry of the upper layer after the command. */
typedef enum {
    UPPER_FILE,
    UPPER_DIR,
    UPPER_WHITEOUT,                         /* removed */
    UPPER_OTHER                             /* a symbolic link, a pipe, a socket, a device */
} UpperKind;

typedef struct {
    char *path;                             /* relative to the working directory */
    UpperKind kind;
    bool opaque;                            /* a directory made again over one of the lower layer: nothing below it shows */
    uint8_t *data;                          /* a file's bytes */
    size_t length;
} UpperEntry;

/* When to give up on a command: the conditions under which a build of a long-running process is interrupted (rec_poll). */
typedef struct {
    bool watch;                             /* look at all (`nutex serve`, `nutex watch`) */
    double deadline_ms;                     /* now_ms() after which to stop (0: none) */
    bool input;                             /* stop when something arrives on stdin */
} ShellStop;

typedef struct {
    int status;                             /* the shell's wait status, as system() returns it */
    bool interrupted;                       /* stopped by ShellStop: nothing it did counts */
    Probe *probes;
    size_t nprobes;
    UpperEntry *upper;
    size_t nupper;
    uint8_t *output;                        /* with `capture`, what it wrote on its standard output (NULL with none) */
    size_t output_length;
    char *untracked;                        /* why the run cannot stand for another one (NULL: it can) */
    char *error;                            /* why the command could not be run at all (NULL: it ran) */
    double ms;                              /* wall time of the run */
} ShellRun;

/* Runs `command` (bytes without a NUL) in `cwd` (absolute, real) with the environment of the process, over these placements. Its
 * standard output is NuTeX's standard error, or with `capture` a file of memory read back into `output` when it has ended (a pipe of
 * pdfTeX's, `\input|"command"`; at most SHELLRUN_OUTPUT_MAX bytes). True when it ran (to its end or until stopped); false with
 * `error` set when it could not be started or its output could not be read. `out` is filled either way and freed by shellrun_free. */
bool shellrun(const char *command, const char *cwd, const Placement *places, size_t nplaces, const ShellStop *stop, bool capture,
              ShellRun *out);
void shellrun_free(ShellRun *run);

#endif
