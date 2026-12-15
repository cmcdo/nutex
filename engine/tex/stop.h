/* Ending a long-running process (`nutex serve`, `nutex watch`) on a signal (stop.c): SIGTERM, SIGHUP, SIGINT and SIGPIPE are
 * caught, and the process leaves through its normal end (a build in progress interrupted, writing nothing; the page files culled,
 * pagefiles_end), with exit status 128 + the signal's number. */
#ifndef NUTEX_TEX_STOP_H
#define NUTEX_TEX_STOP_H

#include <poll.h>

/* Catches the signals from here on, in this process (a child forked later dies of them as before). A signal ignored when the process
 * started (nohup) stays ignored. A failure is said on stderr: that signal then ends the process as before. */
void stop_install(void);
/* The first signal caught, or 0 when none has been. */
int stop_signal(void);
/* poll(2) on `p` (whose fd may be -1: then a sleep of `timeout_ms`) that a caught signal wakes: -1 with errno EINTR once one has
 * been caught (at once when one was before the call), else poll's answer for `p` (1, 0, or -1 with errno). */
int stop_poll(struct pollfd *p, int timeout_ms);
/* The end of the pipe a caught signal makes readable (-1 when the signals are not caught), for a thread that polls on its own (the watch
 * of a shell command, shellrun.c). */
int stop_fd(void);

#endif
