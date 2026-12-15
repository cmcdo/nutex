/* Running one shell command in a sandbox that records what it reads and keeps what it writes (shellrun.h).
 *
 * The child is made by clone() with new user, mount and process namespaces. Before it runs the shell it maps its own user and group,
 * makes a tmpfs that belongs to no directory (fsopen, fsmount), puts the placements into the tmpfs's upper directory, mounts an overlay
 * of the working directory (lower) and that upper directory over the working directory itself, enters it, keeps the tmpfs's descriptor
 * at a fixed number and tells the parent it is ready. The parent takes a copy of that descriptor (pidfd_getfd), so that the upper layer
 * outlives the namespace, attaches to the child with PTRACE_SEIZE and lets it go on; the child installs its seccomp filter and runs
 * /bin/sh -c COMMAND. Between clone() and execve the child only makes system calls: the parent may have other threads, and their locks
 * are copied in whatever state they were.
 *
 * The child is process 1 of its namespace: when the shell ends, the kernel ends every other process of the command, and the child dies
 * with NuTeX (PR_SET_PDEATHSIG, PTRACE_O_EXITKILL). Stopping a command early (ShellStop) is a SIGKILL to it from a watching thread.
 * The tracer is the thread that made the child, and it waits for any child of the process: while a command runs, the engine has no
 * other child (the repack's is ended when a build begins, the session's writer is waited for where it is started), so every child that
 * waitpid reports is a process of the command. */
#define _GNU_SOURCE
#include "shellrun.h"
#include "util.h"
#include "xalloc.h"
#include "stop.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

extern char **environ;

#if defined(__x86_64__)
#define SHELLRUN_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define SHELLRUN_ARCH AUDIT_ARCH_AARCH64
#endif

/* The new mount API (linux/mount.h), by number, so that an older C library does not matter. */
#ifndef FSOPEN_CLOEXEC
#define FSOPEN_CLOEXEC 0x00000001
#endif
#ifndef FSMOUNT_CLOEXEC
#define FSMOUNT_CLOEXEC 0x00000001
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
enum { CFG_SET_FLAG = 0, CFG_SET_STRING = 1, CFG_CMD_CREATE = 6 };

/* Where the child keeps the tmpfs (for the parent's pidfd_getfd) and the pipe it reports on. */
enum { KEEP_FD = 1000, REPORT_FD = 999 };

/* ---- strings ---- */

static char *join_path(const char *base, const char *rel) {
    size_t nb = strlen(base);
    size_t nr = strlen(rel);
    char *out = xmalloc(nb + 1 + nr + 1);
    memcpy(out, base, nb);
    out[nb] = '/';
    memcpy(out + nb + 1, rel, nr + 1);
    return out;
}

/* `path` (absolute) with empty and "." parts left out and each ".." taking the part before it away, as a new string. */
static char *normal_path(const char *path) {
    size_t n = strlen(path);
    char *out = xmalloc(n + 2);
    size_t used = 0;
    size_t i = 0;
    while (i < n) {
        while (i < n && path[i] == '/') {
            i += 1;
        }
        size_t start = i;
        while (i < n && path[i] != '/') {
            i += 1;
        }
        size_t part = i - start;
        if (part == 0) {
            continue;
        }
        if (part == 1 && path[start] == '.') {
            continue;
        }
        if (part == 2 && path[start] == '.' && path[start + 1] == '.') {
            while (used > 0 && out[used - 1] != '/') {
                used -= 1;
            }
            if (used > 0) {
                used -= 1;
            }
            continue;
        }
        out[used] = '/';
        used += 1;
        memcpy(out + used, path + start, part);
        used += part;
    }
    if (used == 0) {
        out[used] = '/';
        used += 1;
    }
    out[used] = 0;
    return out;
}

static char *say(const char *format, const char *a, const char *b) {
    size_t size = strlen(format) + strlen(a) + strlen(b) + 1;
    char *out = xmalloc(size);
    snprintf(out, size, format, a, b);
    return out;
}

/* ---- what the tracer collects ---- */

typedef struct {
    char *path;
    bool existed;                           /* lstat found it when the command first wrote it */
} OutsideWrite;

typedef struct {
    const char *cwd;                        /* the working directory (absolute, real) */
    size_t ncwd;
    Probe *probes;
    size_t nprobes, probe_cap;
    uint32_t *slots;                        /* the probes by (kind, path), open addressing; 0 is empty, else index + 1 */
    size_t slot_cap;
    OutsideWrite *outside;
    size_t noutside, outside_cap;
    char *untracked;
} Trace;

static uint64_t probe_hash(ProbeKind kind, const char *path) {
    uint64_t h = 1469598103934665603ull ^ (uint64_t)kind;
    for (const unsigned char *c = (const unsigned char *)path; *c != 0; ++c) {
        h = (h ^ *c) * 1099511628211ull;
    }
    return h;
}

static void trace_untracked(Trace *t, char *why) {
    if (t->untracked != NULL) {
        free(why);
        return;
    }
    t->untracked = why;
}

static void slots_grow(Trace *t) {
    size_t cap = 1024;
    if (t->slot_cap > 0) {
        cap = t->slot_cap * 2;
    }
    free(t->slots);
    t->slots = xcalloc(cap, sizeof *t->slots);
    t->slot_cap = cap;
    for (size_t i = 0; i < t->nprobes; ++i) {
        size_t slot = probe_hash(t->probes[i].kind, t->probes[i].path) & (cap - 1);
        while (t->slots[slot] != 0) {
            slot = (slot + 1) & (cap - 1);
        }
        t->slots[slot] = (uint32_t)(i + 1);
    }
}

/* Notes that the command looked at `path` (absolute, normal; taken over) in this way. */
static void trace_probe(Trace *t, ProbeKind kind, char *path) {
    if ((t->nprobes + 1) * 2 > t->slot_cap) {
        slots_grow(t);
    }
    size_t mask = t->slot_cap - 1;
    size_t slot = probe_hash(kind, path) & mask;
    while (t->slots[slot] != 0) {
        const Probe *p = &t->probes[t->slots[slot] - 1];
        if (p->kind == kind && strcmp(p->path, path) == 0) {
            free(path);
            return;
        }
        slot = (slot + 1) & mask;
    }
    if (t->nprobes >= SHELLRUN_PROBES_MAX) {
        trace_untracked(t, say("it looked at more than %s%s paths", "65536", ""));
        free(path);
        return;
    }
    t->probes = xgrow(t->probes, &t->probe_cap, t->nprobes + 1, sizeof *t->probes, 64);
    t->probes[t->nprobes].kind = kind;
    t->probes[t->nprobes].path = path;
    t->nprobes += 1;
    t->slots[slot] = (uint32_t)t->nprobes;
}

static void trace_outside_write(Trace *t, char *path) {
    for (size_t i = 0; i < t->noutside; ++i) {
        if (strcmp(t->outside[i].path, path) == 0) {
            free(path);
            return;
        }
    }
    if (t->noutside >= SHELLRUN_PROBES_MAX) {
        trace_untracked(t, say("it wrote more than %s%s paths outside the working directory", "65536", ""));
        free(path);
        return;
    }
    struct stat st;
    bool existed = lstat(path, &st) == 0;
    t->outside = xgrow(t->outside, &t->outside_cap, t->noutside + 1, sizeof *t->outside, 16);
    t->outside[t->noutside].path = path;
    t->outside[t->noutside].existed = existed;
    t->noutside += 1;
}

typedef enum { WHERE_INSIDE, WHERE_OUTSIDE, WHERE_AMBIENT } Where;

static bool has_prefix_dir(const char *path, const char *dir) {
    size_t n = strlen(dir);
    if (strncmp(path, dir, n) != 0) {
        return false;
    }
    return path[n] == 0 || path[n] == '/';
}

/* Where a path is: in the working directory (the overlay), in /proc, /sys or /dev (the machine and the process, whose reads are not
 * inputs, as the clock is not), or elsewhere on the file system. */
static Where where_is(const Trace *t, const char *path) {
    if (strncmp(path, t->cwd, t->ncwd) == 0 && (path[t->ncwd] == 0 || path[t->ncwd] == '/')) {
        return WHERE_INSIDE;
    }
    if (strcmp(t->cwd, "/") == 0) {
        return WHERE_INSIDE;
    }
    if (has_prefix_dir(path, "/proc") || has_prefix_dir(path, "/sys") || has_prefix_dir(path, "/dev")) {
        return WHERE_AMBIENT;
    }
    return WHERE_OUTSIDE;
}

/* Whether a write to an ambient path is not an effect on the files: the null device, the terminal, a descriptor of the process. */
static bool ambient_write_harmless(const char *path) {
    if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/tty") == 0 || strcmp(path, "/dev/stdout") == 0 ||
        strcmp(path, "/dev/stderr") == 0 || strcmp(path, "/dev/zero") == 0) {
        return true;
    }
    if (has_prefix_dir(path, "/dev/fd") || has_prefix_dir(path, "/dev/pts")) {
        return true;
    }
    if (strncmp(path, "/proc/", 6) == 0) {
        const char *rest = strchr(path + 6, '/');
        if (rest != NULL && has_prefix_dir(rest, "/fd")) {
            return true;
        }
    }
    return false;
}

/* ---- reading the tracee ---- */

/* The NUL-terminated string at `address` in process `pid`, or NULL (a bad address: the system call fails for the command too). */
static char *read_string(pid_t pid, uint64_t address) {
    if (address == 0) {
        return NULL;
    }
    size_t cap = 256;
    char *out = xmalloc(cap);
    size_t used = 0;
    for (;;) {
        uint64_t at = address + used;
        size_t page_left = 4096 - (size_t)(at % 4096);
        size_t want = page_left;
        if (want > 256) {
            want = 256;
        }
        if (used + want + 1 > cap) {
            cap = (used + want + 1) * 2;
            out = xrealloc(out, cap);
        }
        struct iovec local = {out + used, want};
        struct iovec remote = {(void *)(uintptr_t)at, want};
        ssize_t got = process_vm_readv(pid, &local, 1, &remote, 1, 0);
        if (got <= 0) {
            free(out);
            return NULL;
        }
        void *nul = memchr(out + used, 0, (size_t)got);
        if (nul != NULL) {
            return out;
        }
        used += (size_t)got;
        if (used > PATH_MAX * 4) {
            free(out);
            return NULL;
        }
    }
}

/* What /proc/PID/NAME links to, or NULL. */
static char *proc_link(pid_t pid, const char *name) {
    char link[64];
    snprintf(link, sizeof link, "/proc/%d/%s", (int)pid, name);
    size_t cap = 256;
    for (;;) {
        char *out = xmalloc(cap);
        ssize_t n = readlink(link, out, cap);
        if (n < 0) {
            free(out);
            return NULL;
        }
        if ((size_t)n < cap) {
            out[n] = 0;
            return out;
        }
        free(out);
        if (cap > PATH_MAX * 4) {
            return NULL;
        }
        cap *= 2;
    }
}

/* The absolute, normal path that `path` names for process `pid` relative to `dirfd` (AT_FDCWD: its working directory), or NULL. */
static char *resolve(pid_t pid, long dirfd, const char *path) {
    if (path[0] == '/') {
        return normal_path(path);
    }
    char *base = NULL;
    if ((int)dirfd == AT_FDCWD) {
        base = proc_link(pid, "cwd");
    } else {
        char name[32];
        snprintf(name, sizeof name, "fd/%d", (int)dirfd);
        base = proc_link(pid, name);
    }
    if (base == NULL || base[0] != '/') {
        free(base);
        return NULL;
    }
    char *joined = join_path(base, path);
    free(base);
    char *out = normal_path(joined);
    free(joined);
    return out;
}

/* ---- the system calls the filter stops at ---- */

typedef enum {
    SC_OPEN,                                /* path, flags */
    SC_OPENAT2,                             /* dirfd, path, struct open_how * */
    SC_CREAT,                               /* path */
    SC_META,                                /* look at a path */
    SC_META_FLAGS,                          /* look at a path, unless AT_EMPTY_PATH with "" (a descriptor) */
    SC_EXEC,
    SC_EXEC_FLAGS,
    SC_LIST,                                /* fd */
    SC_CHANGE,                              /* make or remove the path */
    SC_PAIR,                                /* rename, link: from, to */
    SC_TRUNCATE,
    SC_SETATTR,                             /* change a path's attributes */
    SC_SETATTR_FLAGS,                       /* utimensat: a NULL path is the descriptor */
    SC_SOCKET,
    SC_UNTRACKED
} CallKind;

typedef struct {
    long nr;
    CallKind kind;
    int dirfd;                              /* argument index of the directory descriptor (-1: AT_FDCWD) */
    int path;                               /* argument index of the path */
    int extra;                              /* flags, the second dirfd, or -1 */
    int path2;                              /* the second path (SC_PAIR), or -1 */
    const char *what;                       /* SC_UNTRACKED: what it does */
} Call;

static const Call CALLS[] = {
#ifdef __NR_open
    {__NR_open, SC_OPEN, -1, 0, 1, -1, NULL},
#endif
#ifdef __NR_creat
    {__NR_creat, SC_CREAT, -1, 0, -1, -1, NULL},
#endif
    {__NR_openat, SC_OPEN, 0, 1, 2, -1, NULL},
#ifdef __NR_openat2
    {__NR_openat2, SC_OPENAT2, 0, 1, 2, -1, NULL},
#endif
#ifdef __NR_stat
    {__NR_stat, SC_META, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_lstat
    {__NR_lstat, SC_META, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_newfstatat
    {__NR_newfstatat, SC_META_FLAGS, 0, 1, 3, -1, NULL},
#endif
#ifdef __NR_statx
    {__NR_statx, SC_META_FLAGS, 0, 1, 2, -1, NULL},
#endif
#ifdef __NR_access
    {__NR_access, SC_META, -1, 0, -1, -1, NULL},
#endif
    {__NR_faccessat, SC_META, 0, 1, -1, -1, NULL},
#ifdef __NR_faccessat2
    {__NR_faccessat2, SC_META_FLAGS, 0, 1, 3, -1, NULL},
#endif
#ifdef __NR_readlink
    {__NR_readlink, SC_META, -1, 0, -1, -1, NULL},
#endif
    {__NR_readlinkat, SC_META, 0, 1, -1, -1, NULL},
    {__NR_execve, SC_EXEC, -1, 0, -1, -1, NULL},
#ifdef __NR_execveat
    {__NR_execveat, SC_EXEC_FLAGS, 0, 1, 4, -1, NULL},
#endif
#ifdef __NR_getdents
    {__NR_getdents, SC_LIST, -1, -1, 0, -1, NULL},
#endif
    {__NR_getdents64, SC_LIST, -1, -1, 0, -1, NULL},
#ifdef __NR_mkdir
    {__NR_mkdir, SC_CHANGE, -1, 0, -1, -1, NULL},
#endif
    {__NR_mkdirat, SC_CHANGE, 0, 1, -1, -1, NULL},
#ifdef __NR_rmdir
    {__NR_rmdir, SC_CHANGE, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_unlink
    {__NR_unlink, SC_CHANGE, -1, 0, -1, -1, NULL},
#endif
    {__NR_unlinkat, SC_CHANGE, 0, 1, -1, -1, NULL},
#ifdef __NR_mknod
    {__NR_mknod, SC_CHANGE, -1, 0, -1, -1, NULL},
#endif
    {__NR_mknodat, SC_CHANGE, 0, 1, -1, -1, NULL},
#ifdef __NR_symlink
    {__NR_symlink, SC_CHANGE, -1, 1, -1, -1, NULL},
#endif
    {__NR_symlinkat, SC_CHANGE, 1, 2, -1, -1, NULL},
#ifdef __NR_rename
    {__NR_rename, SC_PAIR, -1, 0, -1, 1, NULL},
#endif
#ifdef __NR_renameat
    {__NR_renameat, SC_PAIR, 0, 1, 2, 3, NULL},
#endif
#ifdef __NR_renameat2
    {__NR_renameat2, SC_PAIR, 0, 1, 2, 3, NULL},
#endif
#ifdef __NR_link
    {__NR_link, SC_PAIR, -1, 0, -1, 1, NULL},
#endif
    {__NR_linkat, SC_PAIR, 0, 1, 2, 3, NULL},
    {__NR_truncate, SC_TRUNCATE, -1, 0, -1, -1, NULL},
#ifdef __NR_chmod
    {__NR_chmod, SC_SETATTR, -1, 0, -1, -1, NULL},
#endif
    {__NR_fchmodat, SC_SETATTR, 0, 1, -1, -1, NULL},
#ifdef __NR_fchmodat2
    {__NR_fchmodat2, SC_SETATTR, 0, 1, -1, -1, NULL},
#endif
#ifdef __NR_chown
    {__NR_chown, SC_SETATTR, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_lchown
    {__NR_lchown, SC_SETATTR, -1, 0, -1, -1, NULL},
#endif
    {__NR_fchownat, SC_SETATTR, 0, 1, -1, -1, NULL},
#ifdef __NR_utime
    {__NR_utime, SC_SETATTR, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_utimes
    {__NR_utimes, SC_SETATTR, -1, 0, -1, -1, NULL},
#endif
#ifdef __NR_futimesat
    {__NR_futimesat, SC_SETATTR, 0, 1, -1, -1, NULL},
#endif
    {__NR_utimensat, SC_SETATTR_FLAGS, 0, 1, -1, -1, NULL},
    {__NR_setxattr, SC_SETATTR, -1, 0, -1, -1, NULL},
    {__NR_lsetxattr, SC_SETATTR, -1, 0, -1, -1, NULL},
    {__NR_removexattr, SC_SETATTR, -1, 0, -1, -1, NULL},
    {__NR_lremovexattr, SC_SETATTR, -1, 0, -1, -1, NULL},
    {__NR_socket, SC_SOCKET, -1, -1, 0, -1, NULL},
    {__NR_mount, SC_UNTRACKED, -1, -1, -1, -1, "it mounts a file system"},
    {__NR_umount2, SC_UNTRACKED, -1, -1, -1, -1, "it unmounts a file system"},
    {__NR_pivot_root, SC_UNTRACKED, -1, -1, -1, -1, "it changes its root"},
    {__NR_chroot, SC_UNTRACKED, -1, -1, -1, -1, "it changes its root"},
    {__NR_setns, SC_UNTRACKED, -1, -1, -1, -1, "it enters a namespace"},
#ifdef __NR_fsopen
    {__NR_fsopen, SC_UNTRACKED, -1, -1, -1, -1, "it mounts a file system"},
    {__NR_open_tree, SC_UNTRACKED, -1, -1, -1, -1, "it mounts a file system"},
#endif
#ifdef __NR_io_uring_setup
    {__NR_io_uring_setup, SC_UNTRACKED, -1, -1, -1, -1, "it uses io_uring"},
#endif
    {__NR_open_by_handle_at, SC_UNTRACKED, -1, -1, -1, -1, "it opens a file by its handle"},
    {__NR_name_to_handle_at, SC_UNTRACKED, -1, -1, -1, -1, "it asks for the handle of a file"},
    {__NR_process_vm_writev, SC_UNTRACKED, -1, -1, -1, -1, "it writes into another process"},
    {__NR_ptrace, SC_UNTRACKED, -1, -1, -1, -1, "it traces another process"},
};

#define CALL_COUNT (sizeof CALLS / sizeof CALLS[0])

static const Call *call_of(long nr) {
    for (size_t i = 0; i < CALL_COUNT; ++i) {
        if (CALLS[i].nr == nr) {
            return &CALLS[i];
        }
    }
    return NULL;
}

/* The filter: a foreign architecture (a 32-bit program) and every call of CALLS stop for the tracer; the rest run. */
static struct sock_filter *filter_make(size_t *length) {
    size_t n = 4 + 2 * CALL_COUNT + 1;
    struct sock_filter *f = xcalloc(n, sizeof *f);
    size_t k = 0;
    f[k] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    k += 1;
    f[k] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SHELLRUN_ARCH, 1, 0);
    k += 1;
    f[k] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE);
    k += 1;
    f[k] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    k += 1;
    for (size_t i = 0; i < CALL_COUNT; ++i) {
        f[k] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)CALLS[i].nr, 0, 1);
        k += 1;
        f[k] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE);
        k += 1;
    }
    f[k] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    k += 1;
    *length = k;
    return f;
}

/* ---- one stop of the tracer ---- */

static void note_read(Trace *t, ProbeKind kind, char *path) {
    switch (where_is(t, path)) {
    case WHERE_INSIDE:
        trace_probe(t, kind, path);
        return;
    case WHERE_OUTSIDE:
        trace_probe(t, kind, path);
        return;
    case WHERE_AMBIENT:
        free(path);
        return;
    }
    free(path);
}

/* A change to `path`: inside the working directory the overlay keeps it and the path is looked at (`kind`: what the change depends
 * on); elsewhere it is a write outside, which is allowed only when it does not outlive the command. */
static void note_change(Trace *t, ProbeKind kind, char *path) {
    switch (where_is(t, path)) {
    case WHERE_INSIDE:
        trace_probe(t, kind, path);
        return;
    case WHERE_OUTSIDE:
        trace_outside_write(t, path);
        return;
    case WHERE_AMBIENT:
        if (!ambient_write_harmless(path)) {
            trace_untracked(t, say("it changes %s%s", path, ""));
        }
        free(path);
        return;
    }
    free(path);
}

static char *path_arg(pid_t pid, const Call *c, const uint64_t *args, int which, int dirfd_index) {
    char *raw = read_string(pid, args[which]);
    if (raw == NULL) {
        return NULL;
    }
    long dirfd = AT_FDCWD;
    if (dirfd_index >= 0) {
        dirfd = (long)(int)args[dirfd_index];
    }
    (void)c;
    char *path = resolve(pid, dirfd, raw);
    free(raw);
    return path;
}

static void note_open(Trace *t, char *path, uint64_t flags) {
    uint64_t access = flags & O_ACCMODE;
    bool writes = access != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) != 0;
    if (!writes) {
        if ((flags & O_PATH) != 0) {
            note_read(t, PROBE_META, path);
            return;
        }
        note_read(t, PROBE_CONTENT, path);
        return;
    }
    if ((flags & O_TRUNC) != 0) {
        note_change(t, PROBE_META, path);
        return;
    }
    /* a write that keeps what the file holds (an append, a write in place, O_CREAT alone) depends on its bytes */
    note_change(t, PROBE_CONTENT, path);
}

static void on_call(Trace *t, pid_t pid, const Call *c, const uint64_t *args) {
    switch (c->kind) {
    case SC_OPEN: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_open(t, path, args[c->extra]);
        }
        return;
    }
    case SC_OPENAT2: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path == NULL) {
            return;
        }
        uint64_t flags = 0;
        struct iovec local = {&flags, sizeof flags};
        struct iovec remote = {(void *)(uintptr_t)args[c->extra], sizeof flags};
        if (process_vm_readv(pid, &local, 1, &remote, 1, 0) != (ssize_t)sizeof flags) {
            /* (a bad struct: the call fails for the command too; taken as a read) */
            flags = 0;
        }
        note_open(t, path, flags);
        return;
    }
    case SC_CREAT: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_change(t, PROBE_META, path);
        }
        return;
    }
    case SC_META: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_read(t, PROBE_META, path);
        }
        return;
    }
    case SC_META_FLAGS:
    case SC_EXEC_FLAGS: {
        char *raw = read_string(pid, args[c->path]);
        if (raw == NULL) {
            return;
        }
        if (raw[0] == 0 && (args[c->extra] & AT_EMPTY_PATH) != 0) {
            free(raw);              /* (the descriptor itself, opened before: already noted) */
            return;
        }
        char *path = resolve(pid, (long)(int)args[c->dirfd], raw);
        free(raw);
        if (path == NULL) {
            return;
        }
        if (c->kind == SC_EXEC_FLAGS) {
            note_read(t, PROBE_CONTENT, path);
            return;
        }
        note_read(t, PROBE_META, path);
        return;
    }
    case SC_EXEC: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_read(t, PROBE_CONTENT, path);
        }
        return;
    }
    case SC_LIST: {
        char name[32];
        snprintf(name, sizeof name, "fd/%d", (int)args[c->extra]);
        char *link = proc_link(pid, name);
        if (link == NULL) {
            return;
        }
        if (link[0] != '/') {
            free(link);             /* (not a directory of the file system) */
            return;
        }
        char *path = normal_path(link);
        free(link);
        note_read(t, PROBE_LIST, path);
        return;
    }
    case SC_CHANGE: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_change(t, PROBE_META, path);
        }
        return;
    }
    case SC_PAIR: {
        char *from = path_arg(pid, c, args, c->path, c->dirfd);
        char *to = path_arg(pid, c, args, c->path2, c->extra);
        if (from != NULL) {
            note_change(t, PROBE_CONTENT, from);
        }
        if (to != NULL) {
            note_change(t, PROBE_META, to);
        }
        return;
    }
    case SC_TRUNCATE: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_change(t, PROBE_CONTENT, path);
        }
        return;
    }
    case SC_SETATTR: {
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_change(t, PROBE_META, path);
        }
        return;
    }
    case SC_SETATTR_FLAGS: {
        if (args[c->path] == 0) {
            return;                 /* (the descriptor itself) */
        }
        char *path = path_arg(pid, c, args, c->path, c->dirfd);
        if (path != NULL) {
            note_change(t, PROBE_META, path);
        }
        return;
    }
    case SC_SOCKET: {
        int domain = (int)args[c->extra];
        if (domain == AF_NETLINK) {
            return;                 /* (the kernel's own: the machine's state, as /proc is) */
        }
        trace_untracked(t, say("it opens a socket%s%s", "", ""));
        return;
    }
    case SC_UNTRACKED:
        trace_untracked(t, say("%s%s", c->what, ""));
        return;
    }
}

/* ---- the child ---- */

typedef struct {
    const char *command;
    const char *cwd;
    const Placement *places;
    size_t nplaces;
    int report_write;                       /* the child says "ready" or why it failed here */
    int go_read;                            /* and waits for the parent's byte here */
    int output;                             /* its standard output: a file of memory (capture), or -1 for NuTeX's stderr */
    uid_t uid;
    gid_t gid;
    const struct sock_filter *filter;
    size_t filter_length;
} ChildArgs;

/* What failed in the child, sent to the parent: a step number and errno, as two ints. */
static void child_fail(const ChildArgs *a, int step) {
    int message[2] = {step, errno};
    ssize_t written = write(a->report_write, message, sizeof message);
    (void)written;                          /* (the parent reads an end of file instead, and says so) */
    _exit(127);
}

static size_t text_length(const char *text) {
    size_t n = 0;
    while (text[n] != 0) {
        n += 1;
    }
    return n;
}

static bool write_text_file(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    size_t n = text_length(text);
    ssize_t written = write(fd, text, n);
    if (close(fd) != 0) {
        return false;
    }
    return written == (ssize_t)n;
}

/* The decimal digits of `value` after `prefix` in out[size] (no stdio between clone and execve). */
static void text_number(char *out, size_t size, const char *prefix, long value) {
    size_t n = text_length(prefix);
    if (n + 24 > size) {
        out[0] = 0;
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        out[i] = prefix[i];
    }
    char digits[24];
    size_t nd = 0;
    unsigned long v = (unsigned long)value;
    if (value < 0) {
        out[n] = '-';
        n += 1;
        v = (unsigned long)(-value);
    }
    do {
        digits[nd] = (char)('0' + v % 10);
        nd += 1;
        v /= 10;
    } while (v != 0);
    while (nd > 0) {
        nd -= 1;
        out[n] = digits[nd];
        n += 1;
    }
    out[n] = 0;
}

static void text_append(char *out, size_t size, const char *more) {
    size_t n = text_length(out);
    size_t m = text_length(more);
    if (n + m + 1 > size) {
        out[0] = 0;
        return;
    }
    for (size_t i = 0; i <= m; ++i) {
        out[n + i] = more[i];
    }
}

/* Makes the directories above `path` (relative) in `dirfd`. */
static bool make_parents(int dirfd, const char *path) {
    char prefix[PATH_MAX];
    size_t n = text_length(path);
    if (n >= sizeof prefix) {
        errno = ENAMETOOLONG;
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (path[i] != '/') {
            continue;
        }
        for (size_t k = 0; k < i; ++k) {
            prefix[k] = path[k];
        }
        prefix[i] = 0;
        if (mkdirat(dirfd, prefix, 0755) != 0 && errno != EEXIST) {
            return false;
        }
    }
    return true;
}

static bool place(int upper, const Placement *p) {
    if (!make_parents(upper, p->path)) {
        return false;
    }
    switch (p->kind) {
    case PLACE_FILE: {
        int fd = openat(upper, p->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            return false;
        }
        size_t done = 0;
        while (done < p->length) {
            ssize_t n = write(fd, p->data + done, p->length - done);
            if (n <= 0) {
                close(fd);
                return false;
            }
            done += (size_t)n;
        }
        return close(fd) == 0;
    }
    case PLACE_WHITEOUT:
        return mknodat(upper, p->path, S_IFCHR | 0600, makedev(0, 0)) == 0;
    case PLACE_DIR:
        if (mkdirat(upper, p->path, 0755) != 0 && errno != EEXIST) {
            return false;
        }
        return true;
    }
    return false;
}

/* `from` at number `to`, closed on execve (dup3 refuses the same number twice). */
static bool move_fd(int from, int to) {
    if (from == to) {
        int flags = fcntl(from, F_GETFD);
        if (flags < 0) {
            return false;
        }
        return fcntl(from, F_SETFD, flags | FD_CLOEXEC) == 0;
    }
    return dup3(from, to, O_CLOEXEC) >= 0;
}

static int fsconfig_call(int fd, unsigned int cmd, const char *key, const char *value) {
    return (int)syscall(SYS_fsconfig, fd, cmd, key, value, 0);
}

static int child_main(void *arg) {
    const ChildArgs *a = arg;
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
        child_fail(a, 1);
    }
    /* the parent waits for "ready" with the other end open: an end of file here means it is gone */
    char byte = 0;
    ssize_t peek = read(a->go_read, &byte, 1);
    if (peek == 0) {
        _exit(127);
    }
    if (fcntl(a->go_read, F_SETFL, 0) != 0) {
        child_fail(a, 1);
    }
    if (setsid() < 0) {
        child_fail(a, 2);
    }
    if (!write_text_file("/proc/self/setgroups", "deny")) {
        child_fail(a, 3);
    }
    char map[64];
    text_number(map, sizeof map, "", (long)a->uid);
    text_append(map, sizeof map, " ");
    char id[32];
    text_number(id, sizeof id, "", (long)a->uid);
    text_append(map, sizeof map, id);
    text_append(map, sizeof map, " 1");
    if (!write_text_file("/proc/self/uid_map", map)) {
        child_fail(a, 4);
    }
    text_number(map, sizeof map, "", (long)a->gid);
    text_append(map, sizeof map, " ");
    text_number(id, sizeof id, "", (long)a->gid);
    text_append(map, sizeof map, id);
    text_append(map, sizeof map, " 1");
    if (!write_text_file("/proc/self/gid_map", map)) {
        child_fail(a, 5);
    }
    if (mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        child_fail(a, 6);
    }
    int fs = (int)syscall(SYS_fsopen, "tmpfs", FSOPEN_CLOEXEC);
    if (fs < 0) {
        child_fail(a, 7);
    }
    if (fsconfig_call(fs, CFG_SET_STRING, "mode", "0700") != 0) {
        child_fail(a, 8);
    }
    if (fsconfig_call(fs, CFG_CMD_CREATE, NULL, NULL) != 0) {
        child_fail(a, 9);
    }
    int tmp = (int)syscall(SYS_fsmount, fs, FSMOUNT_CLOEXEC, 0);
    if (tmp < 0) {
        child_fail(a, 10);
    }
    if (close(fs) != 0) {
        child_fail(a, 11);
    }
    if (mkdirat(tmp, "u", 0755) != 0 || mkdirat(tmp, "w", 0755) != 0) {
        child_fail(a, 12);
    }
    int upper = openat(tmp, "u", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (upper < 0) {
        child_fail(a, 13);
    }
    for (size_t i = 0; i < a->nplaces; ++i) {
        if (!place(upper, &a->places[i])) {
            child_fail(a, 14);
        }
    }
    int lower = open(a->cwd, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (lower < 0) {
        child_fail(a, 15);
    }
    int ov = (int)syscall(SYS_fsopen, "overlay", FSOPEN_CLOEXEC);
    if (ov < 0) {
        child_fail(a, 16);
    }
    char option[96];
    text_number(option, sizeof option, "/proc/self/fd/", (long)lower);
    if (fsconfig_call(ov, CFG_SET_STRING, "lowerdir", option) != 0) {
        child_fail(a, 17);
    }
    text_number(option, sizeof option, "/proc/self/fd/", (long)tmp);
    text_append(option, sizeof option, "/u");
    if (fsconfig_call(ov, CFG_SET_STRING, "upperdir", option) != 0) {
        child_fail(a, 18);
    }
    text_number(option, sizeof option, "/proc/self/fd/", (long)tmp);
    text_append(option, sizeof option, "/w");
    if (fsconfig_call(ov, CFG_SET_STRING, "workdir", option) != 0) {
        child_fail(a, 19);
    }
    if (fsconfig_call(ov, CFG_SET_FLAG, "userxattr", NULL) != 0) {
        child_fail(a, 20);
    }
    if (fsconfig_call(ov, CFG_CMD_CREATE, NULL, NULL) != 0) {
        child_fail(a, 21);
    }
    int ovm = (int)syscall(SYS_fsmount, ov, FSMOUNT_CLOEXEC, 0);
    if (ovm < 0) {
        child_fail(a, 22);
    }
    if (syscall(SYS_move_mount, ovm, "", AT_FDCWD, a->cwd, MOVE_MOUNT_F_EMPTY_PATH) != 0) {
        child_fail(a, 23);
    }
    if (chdir(a->cwd) != 0) {
        child_fail(a, 24);
    }
    if (!move_fd(tmp, KEEP_FD)) {
        child_fail(a, 25);
    }
    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd < 0) {
        child_fail(a, 26);
    }
    int output_fd = 2;
    if (a->output >= 0) {
        output_fd = a->output;
    }
    if (dup2(null_fd, 0) < 0 || dup2(output_fd, 1) < 0) {
        child_fail(a, 27);
    }
    if (!move_fd(a->report_write, REPORT_FD)) {
        child_fail(a, 28);
    }
    int go = a->go_read;
    if (!move_fd(go, REPORT_FD - 1)) {
        child_fail(a, 29);
    }
    /* every other descriptor of NuTeX's goes: the command gets stdin from /dev/null, NuTeX's stderr as stderr and as stdout (or the
     * file of memory that captures it) */
    if (syscall(SYS_close_range, 3, REPORT_FD - 2, 0) != 0 || syscall(SYS_close_range, KEEP_FD + 1, ~0u, 0) != 0) {
        child_fail(a, 30);
    }
    ChildArgs here = *a;
    here.report_write = REPORT_FD;
    here.go_read = REPORT_FD - 1;
    a = &here;
    for (int signo = 1; signo < NSIG; ++signo) {
        if (signo == SIGKILL || signo == SIGSTOP) {
            continue;
        }
        struct sigaction action;
        memset(&action, 0, sizeof action);
        action.sa_handler = SIG_DFL;
        if (sigaction(signo, &action, NULL) != 0 && errno != EINVAL) {
            child_fail(a, 31);
        }
    }
    sigset_t none;
    sigemptyset(&none);
    if (sigprocmask(SIG_SETMASK, &none, NULL) != 0) {
        child_fail(a, 32);
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        child_fail(a, 33);
    }
    int ready[2] = {0, 0};
    if (write(a->report_write, ready, sizeof ready) != (ssize_t)sizeof ready) {
        _exit(127);
    }
    /* the parent attaches, takes the tmpfs and sends one byte; an end of file means it gave up */
    ssize_t got = read(a->go_read, &byte, 1);
    if (got != 1) {
        _exit(127);
    }
    struct sock_fprog program = {(unsigned short)a->filter_length, (struct sock_filter *)a->filter};
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &program) != 0) {
        child_fail(a, 34);
    }
    char *const argv[] = {"sh", "-c", (char *)a->command, NULL};
    execve("/bin/sh", argv, environ);
    child_fail(a, 35);
    return 127;
}

static const char *child_step(int step) {
    switch (step) {
    case 1: return "setting its parent-death signal";
    case 2: return "starting its session";
    case 3: case 4: case 5: return "mapping its user in a new user namespace (are unprivileged user namespaces allowed?)";
    case 6: return "making its mounts private";
    case 7: case 8: case 9: case 10: case 11: case 12: case 13: return "making its private tmpfs";
    case 14: return "putting the build's files into the overlay";
    case 15: return "opening the working directory";
    case 16: case 17: case 18: case 19: case 20: case 21: case 22: return "making an overlay of the working directory";
    case 23: return "mounting the overlay over the working directory";
    case 24: return "entering the working directory";
    case 25: case 26: case 27: case 28: case 29: case 30: return "setting up its descriptors";
    case 31: case 32: return "resetting its signals";
    case 33: return "setting no_new_privs";
    case 34: return "installing its seccomp filter";
    case 35: return "running /bin/sh";
    default: return "starting";
    }
}

/* ---- the watching thread ---- */

typedef struct {
    ShellStop stop;
    pid_t child;
    int wake_read;                          /* the tracer writes a byte when the command is over */
    atomic_int fired;
} Watch;

static void *watch_main(void *arg) {
    Watch *w = arg;
    for (;;) {
        struct pollfd set[3];
        nfds_t n = 0;
        set[n].fd = w->wake_read;
        set[n].events = POLLIN;
        set[n].revents = 0;
        n += 1;
        int stop_at = -1;
        int stop_fd_now = stop_fd();
        if (stop_fd_now >= 0) {
            stop_at = (int)n;
            set[n].fd = stop_fd_now;
            set[n].events = POLLIN;
            set[n].revents = 0;
            n += 1;
        }
        int input_at = -1;
        if (w->stop.input) {
            input_at = (int)n;
            set[n].fd = 0;
            set[n].events = POLLIN;
            set[n].revents = 0;
            n += 1;
        }
        int timeout = -1;
        if (w->stop.deadline_ms > 0) {
            double left = w->stop.deadline_ms - now_ms();
            if (left < 0) {
                left = 0;
            }
            timeout = (int)left + 1;
        }
        int ready = poll(set, n, timeout);
        if (ready < 0 && errno != EINTR) {
            fprintf(stderr, "NuTeX: watching a shell command: poll: %s\n", strerror(errno));
            return NULL;
        }
        if (set[0].revents != 0) {
            return NULL;
        }
        bool fire = stop_signal() != 0;
        if (stop_at >= 0 && set[stop_at].revents != 0 && stop_signal() != 0) {
            fire = true;
        }
        if (input_at >= 0 && (set[input_at].revents & (POLLIN | POLLHUP)) != 0) {
            fire = true;
        }
        if (w->stop.deadline_ms > 0 && now_ms() > w->stop.deadline_ms) {
            fire = true;
        }
        if (fire) {
            atomic_store(&w->fired, 1);
            if (kill(w->child, SIGKILL) != 0 && errno != ESRCH) {
                fprintf(stderr, "NuTeX: stopping a shell command: %s\n", strerror(errno));
            }
            return NULL;
        }
    }
}

/* ---- reading the upper layer back ---- */

typedef struct {
    UpperEntry *items;
    size_t count, cap;
    size_t bytes;
    char *error;
} UpperList;

static void upper_add(UpperList *u, char *path, UpperKind kind, bool opaque, uint8_t *data, size_t length) {
    u->items = xgrow(u->items, &u->cap, u->count + 1, sizeof *u->items, 32);
    UpperEntry *e = &u->items[u->count];
    u->count += 1;
    e->path = path;
    e->kind = kind;
    e->opaque = opaque;
    e->data = data;
    e->length = length;
}

static bool read_fd_all(int fd, size_t limit, uint8_t **data, size_t *length) {
    size_t cap = 4096;
    size_t used = 0;
    uint8_t *buffer = xmalloc(cap);
    for (;;) {
        if (used == cap) {
            cap *= 2;
            buffer = xrealloc(buffer, cap);
        }
        ssize_t n = read(fd, buffer + used, cap - used);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buffer);
            return false;
        }
        if (n == 0) {
            break;
        }
        used += (size_t)n;
        if (used > limit) {
            free(buffer);
            errno = EFBIG;
            return false;
        }
    }
    *data = buffer;
    *length = used;
    return true;
}

static void upper_walk(UpperList *u, int dirfd, const char *prefix) {
    int listing_fd = dup(dirfd);
    if (listing_fd < 0) {
        u->error = say("cannot read the command's files back: %s%s", strerror(errno), "");
        return;
    }
    DIR *dir = fdopendir(listing_fd);
    if (dir == NULL) {
        u->error = say("cannot read the command's files back: %s%s", strerror(errno), "");
        close(listing_fd);
        return;
    }
    char **names = NULL;
    size_t nnames = 0;
    size_t cap = 0;
    for (struct dirent *d = readdir(dir); d != NULL; d = readdir(dir)) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
            continue;
        }
        names = xgrow(names, &cap, nnames + 1, sizeof *names, 16);
        names[nnames] = xstrdup(d->d_name);
        nnames += 1;
    }
    if (closedir(dir) != 0) {
        /* (the listing was read to its end) */
    }
    for (size_t i = 0; i < nnames; ++i) {
        if (u->error != NULL || u->count >= SHELLRUN_UPPER_MAX) {
            if (u->error == NULL) {
                u->error = say("the command wrote more than %s%s files", "65536", "");
            }
            free(names[i]);
            continue;
        }
        char *path = NULL;
        if (prefix[0] == 0) {
            path = xstrdup(names[i]);
        } else {
            path = join_path(prefix, names[i]);
        }
        struct stat st;
        if (fstatat(dirfd, names[i], &st, AT_SYMLINK_NOFOLLOW) != 0) {
            u->error = say("cannot read the command's file %s back: %s", path, strerror(errno));
            free(path);
            free(names[i]);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd, names[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (sub < 0) {
                u->error = say("cannot read the command's directory %s back: %s", path, strerror(errno));
                free(path);
                free(names[i]);
                continue;
            }
            char flag[8];
            ssize_t got = fgetxattr(sub, "user.overlay.opaque", flag, sizeof flag);
            bool opaque = got == 1 && flag[0] == 'y';
            upper_add(u, xstrdup(path), UPPER_DIR, opaque, NULL, 0);
            upper_walk(u, sub, path);
            if (close(sub) != 0) {
                /* (read only) */
            }
            free(path);
        } else if (S_ISREG(st.st_mode)) {
            int fd = openat(dirfd, names[i], O_RDONLY | O_CLOEXEC);
            uint8_t *data = NULL;
            size_t length = 0;
            if (fd < 0 || !read_fd_all(fd, SHELLRUN_UPPER_BYTES_MAX - u->bytes, &data, &length)) {
                u->error = say("cannot read the command's file %s back: %s", path, strerror(errno));
                if (fd >= 0) {
                    close(fd);
                }
                free(path);
                free(names[i]);
                continue;
            }
            if (close(fd) != 0) {
                /* (read only) */
            }
            u->bytes += length;
            upper_add(u, path, UPPER_FILE, false, data, length);
        } else if (S_ISCHR(st.st_mode) && st.st_rdev == makedev(0, 0)) {
            upper_add(u, path, UPPER_WHITEOUT, false, NULL, 0);
        } else {
            upper_add(u, path, UPPER_OTHER, false, NULL, 0);
        }
        free(names[i]);
    }
    free(names);
}

/* ---- the run ---- */

static void trace_free(Trace *t) {
    free(t->slots);
    for (size_t i = 0; i < t->noutside; ++i) {
        free(t->outside[i].path);
    }
    free(t->outside);
}

static void close_or_say(int fd, const char *what) {
    if (fd < 0) {
        return;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "NuTeX: closing %s: %s\n", what, strerror(errno));
    }
}

/* Waits for every process of the command, handling their stops. Returns the wait status of the child (process 1). */
static int trace_loop(Trace *t, pid_t child) {
    int child_status = 0;
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, __WALL);
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != ECHILD) {
                fprintf(stderr, "NuTeX: waiting for a shell command: %s\n", strerror(errno));
            }
            return child_status;
        }
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (pid == child) {
                child_status = status;
            }
            continue;
        }
        if (!WIFSTOPPED(status)) {
            continue;
        }
        int sig = WSTOPSIG(status);
        int event = (status >> 16) & 0xffff;
        long deliver = 0;
        if (sig == SIGTRAP && event == PTRACE_EVENT_SECCOMP) {
            struct __ptrace_syscall_info info;
            memset(&info, 0, sizeof info);
            long got = ptrace(PTRACE_GET_SYSCALL_INFO, pid, (void *)sizeof info, &info);
            if (got <= 0 || info.op != PTRACE_SYSCALL_INFO_SECCOMP) {
                trace_untracked(t, say("NuTeX could not read one of its system calls%s%s", "", ""));
            } else if (info.arch != SHELLRUN_ARCH) {
                trace_untracked(t, say("it makes a system call of another architecture (a 32-bit program)%s%s", "", ""));
            } else {
                const Call *c = call_of((long)info.seccomp.nr);
                if (c != NULL) {
                    on_call(t, pid, c, info.seccomp.args);
                }
            }
        } else if (sig == SIGTRAP && event != 0) {
            /* fork, clone, exec, exit events: nothing to do */
        } else if (event == PTRACE_EVENT_STOP) {
            /* a new process attached, or a group stop: it goes on */
        } else {
            deliver = sig;
        }
        if (ptrace(PTRACE_CONT, pid, NULL, (void *)deliver) != 0 && errno != ESRCH) {
            fprintf(stderr, "NuTeX: resuming a shell command: %s\n", strerror(errno));
        }
    }
}

static void run_fail(ShellRun *out, char *why) {
    if (out->error == NULL) {
        out->error = why;
        return;
    }
    free(why);
}

/* The standard output a command wrote into the file of memory `fd` (capture): into out->output. False with out->error set when it
 * cannot be read or is longer than SHELLRUN_OUTPUT_MAX. */
static bool output_read(int fd, ShellRun *out) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        run_fail(out, say("cannot read the command's output: %s%s", strerror(errno), ""));
        return false;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)SHELLRUN_OUTPUT_MAX) {
        run_fail(out, say("its output is longer than %s%s", "1 GiB", ""));
        return false;
    }
    size_t length = (size_t)st.st_size;
    uint8_t *data = xmalloc(length + 1);
    size_t done = 0;
    while (done < length) {
        ssize_t got = pread(fd, data + done, length - done, (off_t)done);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            run_fail(out, say("cannot read the command's output: %s%s", strerror(errno), ""));
            free(data);
            return false;
        }
        if (got == 0) {
            break;                          /* (the file cannot shrink: nothing writes it now; what was read is what there is) */
        }
        done += (size_t)got;
    }
    data[done] = 0;
    out->output = data;
    out->output_length = done;
    return true;
}

bool shellrun(const char *command, const char *cwd, const Placement *places, size_t nplaces, const ShellStop *stop, bool capture,
              ShellRun *out) {
    memset(out, 0, sizeof *out);
    double t0 = now_ms();
#ifndef SHELLRUN_ARCH
    (void)command;
    (void)cwd;
    (void)places;
    (void)nplaces;
    (void)stop;
    (void)capture;
    run_fail(out, xstrdup("shell escape is not implemented on this processor"));
    return false;
#else
    int output = -1;
    if (capture) {
        output = (int)syscall(SYS_memfd_create, "nutex-shell-output", MFD_CLOEXEC);
        if (output < 0) {
            run_fail(out, say("cannot make a file for its output: %s%s", strerror(errno), ""));
            return false;
        }
    }
    int report[2] = {-1, -1};
    int go[2] = {-1, -1};
    if (pipe2(report, O_CLOEXEC) != 0 || pipe2(go, O_CLOEXEC) != 0) {
        run_fail(out, say("cannot make a pipe: %s%s", strerror(errno), ""));
        close_or_say(report[0], "a pipe");
        close_or_say(report[1], "a pipe");
        close_or_say(output, "the command's output");
        return false;
    }
    if (fcntl(go[0], F_SETFL, O_NONBLOCK) != 0) {
        run_fail(out, say("cannot set up a pipe: %s%s", strerror(errno), ""));
        close_or_say(report[0], "a pipe");
        close_or_say(report[1], "a pipe");
        close_or_say(go[0], "a pipe");
        close_or_say(go[1], "a pipe");
        close_or_say(output, "the command's output");
        return false;
    }
    size_t filter_length = 0;
    struct sock_filter *filter = filter_make(&filter_length);
    ChildArgs args = {command, cwd, places, nplaces, report[1], go[0], output, getuid(), getgid(), filter, filter_length};
    size_t stack_size = 256 * 1024;
    uint8_t *stack = xmalloc(stack_size);
    int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | SIGCHLD;
    pid_t child = clone(child_main, stack + stack_size, flags, &args);
    close_or_say(report[1], "a pipe");
    if (child < 0) {
        run_fail(out, say("cannot start it in new namespaces: %s%s", strerror(errno), ""));
        close_or_say(report[0], "a pipe");
        close_or_say(go[0], "a pipe");
        close_or_say(go[1], "a pipe");
        close_or_say(output, "the command's output");
        free(stack);
        free(filter);
        return false;
    }
    /* the child's go pipe was non-blocking for its first look; its wait for the byte blocks */
    int message[2] = {0, 0};
    ssize_t got = read(report[0], message, sizeof message);
    while (got < 0 && errno == EINTR) {
        got = read(report[0], message, sizeof message);
    }
    int tmp_fd = -1;
    bool ok = got == (ssize_t)sizeof message && message[0] == 0;
    if (!ok) {
        if (got == (ssize_t)sizeof message) {
            errno = message[1];
            run_fail(out, say("cannot run it: %s failed: %s", child_step(message[0]), strerror(message[1])));
        } else {
            run_fail(out, say("cannot run it: the sandbox ended before it was ready%s%s", "", ""));
        }
    }
    if (ok) {
        int pidfd = (int)syscall(SYS_pidfd_open, child, 0);
        if (pidfd < 0) {
            run_fail(out, say("cannot run it: pidfd_open: %s%s", strerror(errno), ""));
            ok = false;
        } else {
            tmp_fd = (int)syscall(SYS_pidfd_getfd, pidfd, KEEP_FD, 0);
            if (tmp_fd < 0) {
                run_fail(out, say("cannot run it: pidfd_getfd: %s%s", strerror(errno), ""));
                ok = false;
            }
            close_or_say(pidfd, "a pidfd");
        }
    }
    if (ok) {
        long options = PTRACE_O_TRACESECCOMP | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC |
                       PTRACE_O_EXITKILL;
        if (ptrace(PTRACE_SEIZE, child, NULL, (void *)options) != 0) {
            run_fail(out, say("cannot trace it: %s%s", strerror(errno), ""));
            ok = false;
        }
    }
    if (ok) {
        char byte = 1;
        if (write(go[1], &byte, 1) != 1) {
            run_fail(out, say("cannot start it: %s%s", strerror(errno), ""));
            ok = false;
        }
    }
    close_or_say(go[1], "a pipe");
    close_or_say(go[0], "a pipe");
    if (!ok) {
        if (kill(child, SIGKILL) != 0 && errno != ESRCH) {
            fprintf(stderr, "NuTeX: stopping a shell command: %s\n", strerror(errno));
        }
    }
    Trace t;
    memset(&t, 0, sizeof t);
    t.cwd = cwd;
    t.ncwd = strlen(cwd);
    Watch watch;
    memset(&watch, 0, sizeof watch);
    pthread_t watcher;
    bool watching = false;
    int wake[2] = {-1, -1};
    if (ok && stop != NULL && stop->watch) {
        watch.stop = *stop;
        watch.child = child;
        atomic_init(&watch.fired, 0);
        if (pipe2(wake, O_CLOEXEC) != 0) {
            fprintf(stderr, "NuTeX: cannot watch a shell command: %s; it is not interrupted\n", strerror(errno));
        } else {
            watch.wake_read = wake[0];
            int made = pthread_create(&watcher, NULL, watch_main, &watch);
            if (made != 0) {
                fprintf(stderr, "NuTeX: cannot watch a shell command: %s; it is not interrupted\n", strerror(made));
            } else {
                watching = true;
            }
        }
    }
    out->status = trace_loop(&t, child);
    if (watching) {
        char byte = 0;
        if (write(wake[1], &byte, 1) != 1) {
            fprintf(stderr, "NuTeX: ending the watch of a shell command: %s\n", strerror(errno));
        }
        int joined = pthread_join(watcher, NULL);
        if (joined != 0) {
            fprintf(stderr, "NuTeX: ending the watch of a shell command: %s\n", strerror(joined));
        }
        out->interrupted = atomic_load(&watch.fired) != 0;
    }
    close_or_say(wake[0], "a pipe");
    close_or_say(wake[1], "a pipe");
    if (ok && !out->interrupted) {
        /* the report pipe closed on execve: a message on it now is the child's failure to run /bin/sh */
        int late[2] = {0, 0};
        ssize_t n = read(report[0], late, sizeof late);
        if (n == (ssize_t)sizeof late) {
            run_fail(out, say("cannot run it: %s failed: %s", child_step(late[0]), strerror(late[1])));
            ok = false;
        }
    }
    close_or_say(report[0], "a pipe");
    free(stack);
    free(filter);
    out->probes = t.probes;
    out->nprobes = t.nprobes;
    t.probes = NULL;
    for (size_t i = 0; i < t.noutside && t.untracked == NULL; ++i) {
        struct stat st;
        bool exists = lstat(t.outside[i].path, &st) == 0;
        if (t.outside[i].existed || exists) {
            trace_untracked(&t, say("it changed %s, outside the working directory%s", t.outside[i].path, ""));
        }
    }
    out->untracked = t.untracked;
    t.untracked = NULL;
    trace_free(&t);
    if (ok && !out->interrupted) {
        int upper = openat(tmp_fd, "u", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (upper < 0) {
            run_fail(out, say("cannot read the command's files back: %s%s", strerror(errno), ""));
            ok = false;
        } else {
            UpperList u;
            memset(&u, 0, sizeof u);
            upper_walk(&u, upper, "");
            close_or_say(upper, "the command's files");
            out->upper = u.items;
            out->nupper = u.count;
            if (u.error != NULL) {
                run_fail(out, u.error);
                ok = false;
            }
        }
    }
    close_or_say(tmp_fd, "the command's files");
    if (ok && !out->interrupted && output >= 0) {
        if (!output_read(output, out)) {
            ok = false;
        }
    }
    close_or_say(output, "the command's output");
    out->ms = now_ms() - t0;
    return ok;
#endif
}

void shellrun_free(ShellRun *run) {
    for (size_t i = 0; i < run->nprobes; ++i) {
        free(run->probes[i].path);
    }
    free(run->probes);
    for (size_t i = 0; i < run->nupper; ++i) {
        free(run->upper[i].path);
        free(run->upper[i].data);
    }
    free(run->upper);
    free(run->output);
    free(run->untracked);
    free(run->error);
    memset(run, 0, sizeof *run);
}
