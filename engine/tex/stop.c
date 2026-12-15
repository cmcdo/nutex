/* Ending a long-running process on a signal (stop.h).
 *
 * The handler only notes the signal: it stores its number and writes a byte to a pipe of its own. The process then leaves the way
 * `quit` leaves, at the next point that looks: a build in progress is interrupted at its next poll (rec_poll), as --interrupt-on-input
 * interrupts it, so that it writes nothing, and a wait for input (stop_poll) returns at once. The work of ending (culling the page
 * files, saving the session) is then done by ordinary code, outside the handler. Culling in the handler instead would need the list
 * in a form only async-signal-safe calls use, and it would end the process wherever the signal landed: in the middle of a commit
 * of the build's files (stage.c), which must not be left half done. Here a commit under way finishes first.
 *
 * The pipe is what makes the wait reliable: a signal that arrives between a look at the flag and the poll that follows still wakes
 * the poll, and a signal taken by another thread (the PDF writer's pool) wakes the main thread's poll too. The handler is installed
 * with SA_RESTART, so that the reads and writes elsewhere are not cut short by it: only the polls and sleeps, which return EINTR
 * regardless, see it, and they look at the flag.
 *
 * A child the process forks (the session's writer, the repack's) inherits the handler; there it puts back the default action and
 * raises the signal again, so a child dies of it as it did before. */
#define _POSIX_C_SOURCE 200809L
#include "stop.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "the handler stores to an atomic int, which must be lock-free");

static atomic_int g_signal;
static int g_pipe_read = -1;
static int g_pipe_write = -1;
static pid_t g_owner;

static const int STOP_SIGNALS[] = {SIGTERM, SIGHUP, SIGINT, SIGPIPE};

static void on_signal(int signo) {
    int saved_errno = errno;
    if (getpid() != g_owner) {
        /* a forked child: the default action, as before the handler (the signal is blocked until the handler returns, then taken) */
        struct sigaction fallback;
        memset(&fallback, 0, sizeof fallback);
        fallback.sa_handler = SIG_DFL;
        sigemptyset(&fallback.sa_mask);
        sigaction(signo, &fallback, NULL);  /* (cannot fail for these signals; nowhere to say it in a handler) */
        raise(signo);
        errno = saved_errno;
        return;
    }
    int none = 0;
    atomic_compare_exchange_strong(&g_signal, &none, signo);   /* (the first signal is the one the exit status names) */
    if (g_pipe_write >= 0) {
        char byte = 0;
        ssize_t written = write(g_pipe_write, &byte, 1);
        (void)written;                      /* (a full pipe is already readable: the byte is not needed) */
    }
    errno = saved_errno;
}

static bool set_flags(int fd) {
    int fd_flags = fcntl(fd, F_GETFD);
    if (fd_flags < 0) {
        return false;
    }
    if (fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) != 0) {
        return false;
    }
    int status_flags = fcntl(fd, F_GETFL);
    if (status_flags < 0) {
        return false;
    }
    if (fcntl(fd, F_SETFL, status_flags | O_NONBLOCK) != 0) {
        return false;
    }
    return true;
}

void stop_install(void) {
    g_owner = getpid();
    int fds[2];
    if (pipe(fds) != 0) {
        fprintf(stderr, "NuTeX: cannot make the pipe that signals wake: %s; SIGTERM, SIGHUP, SIGINT and SIGPIPE end the process "
                "at once, and the page files it wrote are removed by the next run\n", strerror(errno));
        return;
    }
    if (!set_flags(fds[0]) || !set_flags(fds[1])) {
        fprintf(stderr, "NuTeX: cannot set up the pipe that signals wake: %s; SIGTERM, SIGHUP, SIGINT and SIGPIPE end the process "
                "at once, and the page files it wrote are removed by the next run\n", strerror(errno));
        if (close(fds[0]) != 0) {
            fprintf(stderr, "NuTeX: closing the signal pipe: %s\n", strerror(errno));
        }
        if (close(fds[1]) != 0) {
            fprintf(stderr, "NuTeX: closing the signal pipe: %s\n", strerror(errno));
        }
        return;
    }
    g_pipe_read = fds[0];
    g_pipe_write = fds[1];
    size_t count = sizeof STOP_SIGNALS / sizeof STOP_SIGNALS[0];
    for (size_t i = 0; i < count; ++i) {
        int signo = STOP_SIGNALS[i];
        struct sigaction old;
        if (sigaction(signo, NULL, &old) != 0) {
            fprintf(stderr, "NuTeX: cannot look at the action of signal %d: %s; it ends the process at once\n", signo,
                    strerror(errno));
            continue;
        }
        if (old.sa_handler == SIG_IGN) {
            continue;                       /* (ignored when the process started, as nohup does: it stays ignored) */
        }
        struct sigaction action;
        memset(&action, 0, sizeof action);
        action.sa_handler = on_signal;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        for (size_t k = 0; k < count; ++k) {
            sigaddset(&action.sa_mask, STOP_SIGNALS[k]);
        }
        if (sigaction(signo, &action, NULL) != 0) {
            fprintf(stderr, "NuTeX: cannot catch signal %d: %s; it ends the process at once\n", signo, strerror(errno));
        }
    }
}

int stop_signal(void) {
    return atomic_load(&g_signal);
}

int stop_fd(void) {
    return g_pipe_read;
}

int stop_poll(struct pollfd *p, int timeout_ms) {
    if (stop_signal() != 0) {
        errno = EINTR;
        return -1;
    }
    struct pollfd set[2];
    set[0] = *p;
    set[1].fd = g_pipe_read;                /* (-1 when not installed: poll leaves it out) */
    set[1].events = POLLIN;
    set[1].revents = 0;
    int ready = poll(set, 2, timeout_ms);
    p->revents = set[0].revents;
    if (stop_signal() != 0) {
        errno = EINTR;
        return -1;
    }
    if (ready < 0) {
        return -1;
    }
    if (set[0].revents != 0) {
        return 1;
    }
    return 0;
}
