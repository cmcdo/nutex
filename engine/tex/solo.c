/* A fork from a process that has one thread.
 *
 * A child of fork has one thread, the one that called fork, and every lock of the process in the state it had at that moment. When
 * another thread held a lock then, the child waits for it forever as soon as it takes it, and a parent that waits for the child
 * waits with it. The session's writers (session.c: the saved session and the repack) are children that run a great deal of code:
 * malloc, stdio, the codec. glibc's malloc and stdio take their locks across a fork, but not every allocator does (the address
 * sanitizer's does not: a child that allocates while another thread was inside malloc at the fork waits forever), nor libcurl, nor
 * any lock of the engine's own.
 *
 * So a fork is made only from a process that has no thread but the caller's. The threads the engine runs between builds are the
 * writer's (pdfout.c), which wait for the next round, and those libcurl keeps for its resolver (fetch.c), which end a while after
 * the last lookup; both are stopped and joined here, and start again when they are next needed (a session's load, session.c, joins
 * its threads before it returns). That no other thread is left is then checked, not assumed: /proc/self/task, which lists every
 * thread of the process, must list the caller alone. A thread that has returned from its function and been joined can still be
 * listed for a moment while the kernel tears it down; the list is read again for up to SOLO_WAIT_MS. A thread still listed after that
 * is one this file does not know of, and no fork is made: the caller says so and does without the child. Once the caller is alone
 * nothing can start another thread before the fork, as nothing else runs. */
#define _POSIX_C_SOURCE 200809L
#include "solo.h"

#include "pdfout.h"
#include "store.h"
#include "texlive.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    SOLO_WAIT_MS = 100,             /* how long a joined thread may still be listed */
    SOLO_PAUSE_US = 100             /* between two readings of the list */
};

/* The threads /proc/self/task lists; -1 with the reason in `why` when it cannot be read. */
static long task_count(char *why, size_t why_size) {
    DIR *dir = opendir("/proc/self/task");
    if (dir == NULL) {
        snprintf(why, why_size, "the threads of the process cannot be listed (/proc/self/task: %s)", strerror(errno));
        return -1;
    }
    long count = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (entry == NULL) {
            break;
        }
        if (entry->d_name[0] == '.') {
            continue;
        }
        count += 1;
    }
    int read_errno = errno;
    if (closedir(dir) != 0) {
        snprintf(why, why_size, "closing /proc/self/task: %s", strerror(errno));
        return -1;
    }
    if (read_errno != 0) {
        snprintf(why, why_size, "the threads of the process cannot be listed (/proc/self/task: %s)", strerror(read_errno));
        return -1;
    }
    return count;
}

/* Whether the calling thread is the only one listed, within SOLO_WAIT_MS; false with the reason in `why`. */
static bool alone(char *why, size_t why_size) {
    long waited_us = 0;
    for (;;) {
        long count = task_count(why, why_size);
        if (count < 0) {
            return false;
        }
        if (count == 1) {
            return true;
        }
        if (waited_us >= (long)SOLO_WAIT_MS * 1000) {
            snprintf(why, why_size, "threads besides this one still running after %d ms: %ld", (int)SOLO_WAIT_MS, count - 1);
            return false;
        }
        struct timespec pause = {0, (long)SOLO_PAUSE_US * 1000};
        if (nanosleep(&pause, NULL) != 0 && errno != EINTR) {
            snprintf(why, why_size, "waiting for the threads to end: %s", strerror(errno));
            return false;
        }
        waited_us += SOLO_PAUSE_US;
    }
}

/* NUTEX_FAULT=solothread: a thread that this file does not know of, started before the first fork and never ending. No fork may be
 * made: the repacks are not started and the saves are made in the process (tests/test_freeze.py SoloFaults). */
static void *stranger_main(void *arg) {
    (void)arg;
    for (;;) {
        pause();
    }
    return NULL;
}

static void start_stranger(void) {
    static bool started = false;
    if (started) {
        return;
    }
    started = true;
    pthread_attr_t attr;
    int e = pthread_attr_init(&attr);
    if (e != 0) {
        fprintf(stderr, "NuTeX: the fault solothread: pthread_attr_init: %s\n", strerror(e));
        return;
    }
    e = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (e == 0) {
        pthread_t thread;
        e = pthread_create(&thread, &attr, stranger_main, NULL);
    }
    if (e != 0) {
        fprintf(stderr, "NuTeX: the fault solothread: its thread: %s\n", strerror(e));
    }
    pthread_attr_destroy(&attr);            /* (cannot fail on an initialised attribute object) */
}

pid_t solo_fork(char *why, size_t why_size) {
    if (store_fault("solothread")) {
        start_stranger();
    }
    pdf_threads_stop();
    texlive_threads_stop();
    if (!alone(why, why_size)) {
        return -1;
    }
    /* (what stdio holds is written before the child has a copy of it; the child ends with _exit, which writes none of it, so a
     * failure here is said and the fork goes on) */
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
    if (fflush(stderr) != 0) {
        /* (stderr is unbuffered: nothing is held, and nowhere is left to say it) */
    }
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(why, why_size, "fork: %s", strerror(errno));
        return -1;
    }
    return pid;
}
