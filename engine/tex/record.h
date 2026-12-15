/* Record and replay (docs/tex-core-roadmap.md, section 5): units, write logs, the warm rebuild
 * algorithm, and the session that keeps the interpreter alive between builds. */
#ifndef NUTEX_TEX_RECORD_H
#define NUTEX_TEX_RECORD_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

typedef struct Rec Rec;

typedef struct {
    const char *input, *log_path, *jobname, *output_dir;
    bool etex, stats;
    bool unicode;                   /* a Unicode document (docs/tex-core-roadmap.md 5.92): fixed for the session, and the format's */
    bool kind_from_files;           /* an 8-bit session gives way when its build opens a package file that needs a Unicode engine
                                       (session_wants_unicode); off with --fmt and --ini */
    bool long_running;              /* `nutex serve`, `nutex watch`: the process builds again and again, and a build may be interrupted.
                                       In every kind of run a build with an error leaves every file of the last good build on disk and
                                       writes LOG.failed (rec_build.c, build_failed) */
    const char *pdf_path;           /* -o: where the PDF goes (NULL: none is written) */
    const uint8_t *fmt_data;        /* the format snapshot the session starts from (NULL: INITEX) */
    size_t fmt_len, fmt_payload;
    bool draft;                     /* --draft: an undefined control sequence is drawn in red (draft.c) and a build that ran to its end whose
                                       only errors were undefined control sequences writes its files as a good one does (rec_build.c,
                                       build_failed). Fixed for the session; the format never has it */
    bool shell_escape;              /* --shell-escape: \write18 runs its command (shell.c). Fixed for the session, and part of its identity
                                       with the environment; the format never has it */
    struct TreeIndex *tex_tree;     /* the index of the TeX tree if the caller has built it already (the check of the format's
                                       manifest looks names up in it), or NULL: the session owns it and hands it to its state */
    const char *build_id;           /* the engine build (BUILD_ID): part of a saved session's identity */
    const char *session_dir;        /* where saved sessions are kept (5.44; the cache directory), or NULL: none is loaded or saved */
} CoreConfig;

/* A session owns the interpreter state after the last kept build (docs/tex-core-roadmap.md 5.21). */
Rec *session_new(const CoreConfig *config);
/* Builds the input in one pass (an INITEX test): cold the first time (or after an abandoned first build), warm afterwards, and
 * writes the outputs when the build ended well; a build with an error writes only its transcript, LOG.failed (stage.h). Returns the
 * exit status of the build. `*committed` says whether the build was kept: it ran to its end, with or without errors, and its units
 * are the session's timeline now. A build stopped by a fatal error or an interruption is abandoned: the session keeps the timeline
 * it had. */
int session_build(Rec *rec, bool *committed);
/* The same, with passes repeated while a pass writes a file (.aux ...) that differs from the one the build saw before it (at most 5
 * passes), and BibTeX or Biber after each kept pass. */
int session_build_settled(Rec *rec, bool *committed);
/* Where the transcript of the last build was written (LOG, or LOG.failed for a build with an error), or NULL (stdout, or an
 * interrupted build). */
const char *session_transcript_path(const Rec *rec);
/* Whether the session writes the file `name` (canonical, as buffers.c gives it): the PDF, the transcript (and LOG.failed), or a file the
 * last kept build wrote (.aux ...). Such a file is never one a client may buffer. */
bool session_writes_file(const Rec *rec, const char *name);
/* The counters of the last build as one JSON object. */
void session_stats_json(const Rec *rec, FILE *out);
void session_free(Rec *rec);
/* Frees the units of the timelines that kept builds replaced, which a build keeps until it is no longer waited for (5.64): a
 * long-running process calls it after its reply. Nothing a build does depends on when. */
void session_free_replaced(Rec *rec);
/* Release at most 32 retired units; true if another slice remains. Engine thread only. */
bool session_release_slice(Rec *rec);
/* The idle pass (docs/tex-core-roadmap.md 5.85, rec_freeze.c): between builds, runs of units more than NUTEX_FREEZE_WINDOW pages
 * (default 10) from the last edit and from the pages shown are replaced by one level-2 span each. session_freeze_slice does a slice of
 * that work (about 2 ms) and says whether more is left; session_freeze_all does all of it. Never during a build; nothing a build does
 * depends on whether or when they ran, only how long it takes. */
bool session_freeze_slice(Rec *rec);
void session_freeze_all(Rec *rec);
/* Whether NUTEX_FREEZE_EAGER asks for the whole pass after every kept build (tests and the fuzzer). */
bool session_freeze_eager(const Rec *rec);

/* Saved sessions (docs/tex-core-roadmap.md 5.44 and 5.47, session.c). session_restore loads the saved session of this document, if
 * there is one whose identity is this run's and that checks out, into a session that has not built yet: true when it did, and the
 * next build is warm. It first waits for a process still writing that session. session_store saves the session after a kept build
 * that changed it (nothing when no build was kept since the load or the last save), in a child process forked once no other thread
 * runs (solo.c): SESSION_SAVE_CHILD so that the next build need not wait, session_store_wait waiting for it; SESSION_SAVE_DETACHED one
 * that the caller, about to exit, leaves to finish on its own (a run that starts meanwhile waits for it). When no child can be made
 * (another thread still runs, or fork fails), a detached save is written in this process, and one the caller waits for is left for
 * the next. */
typedef enum { SESSION_SAVE_CHILD, SESSION_SAVE_DETACHED } SessionSave;
bool session_restore(Rec *rec);
void session_store(Rec *rec, SessionSave how);
/* What session_store does before it writes (the replaced units freed, the state at the timeline's end, far regions frozen), done
 * ahead of it: a one-shot run prints its statistics after this and before session_store starts the detached writer, so that the
 * writer's messages (NUTEX_SESSION_DEBUG) cannot land inside that line, and the statistics count what the session holds. */
void session_store_prepare(Rec *rec);
void session_store_wait(Rec *rec);
/* Whether session_store would write: sessions are on and a build was kept since the last save. */
bool session_store_pending(const Rec *rec);
/* The repack (docs/tex-core-roadmap.md 5.87, 5.88, session.c): between builds, once the freeze pass is done, the state encoded as a
 * session by a child and loaded back in place of the live one, which takes far less memory. session_repack_due says whether the
 * process has grown enough for one (and, after a load, takes the size the next is measured against); the caller waits until nothing
 * has been asked for session_repack_idle_ms (NUTEX_REPACK_IDLE_MS) and calls session_repack_begin, which starts the child (false,
 * said, when it could not). session_repack_slice then says whether it is still in progress (true: call again soon) and loads it when
 * the child is done; session_repack_cancel ends one in progress (before a build, at exit); session_repack_now does all of it in this
 * process, and session_repack_eager says whether NUTEX_REPACK_EAGER asks for that after every build (tests and the fuzzer).
 * session_repack_settling: a repack was loaded and the size after it is not yet taken (the idle work runs the freeze pass over the
 * loaded state first, core.c). */
bool session_repack_settling(const Rec *R);
bool session_repack_due(Rec *rec);
int session_repack_idle_ms(void);
bool session_repack_begin(Rec *rec);
bool session_repack_slice(Rec *rec);
void session_repack_cancel(Rec *rec);
void session_repack_now(Rec *rec);
bool session_repack_eager(void);

/* Lazy reflow (docs/tex-core-roadmap.md 5.84; docs/nutex.md, "Lazy builds"). The first pass of a warm build pauses at the first
 * unit boundary where `target` pages have been shipped (session_lazy_target, before the build or from the hook; 0: no pause) and
 * calls the hook with `reached` true. A first pass of a build of several passes (session_build_settled: a pass that wrote a file
 * that differs from the disk's, the .aux or the .bcf, is followed by BibTeX or Biber and another pass) that reaches its end without
 * having paused (the last page shown is the document's last, or past it) pauses there instead, before it writes anything. From then on, until the build ends (its later passes too), it calls the hook with `reached`
 * false at a unit boundary whenever input is waiting on stdin. Nothing is written while it is paused: the outputs are written when
 * the pass ends, as always. The hook answers the client and returns LAZY_GO_ON (the build goes on) or LAZY_DISCARD: the build is
 * abandoned as an interrupted build is (5.21: status 130, nothing written by the pass, the session keeps its timeline), and
 * session_lazy_discarded says so until the next build. The hook may look at the build in progress through the functions below and
 * change the view (pdf_view_set, then session_view_sync), never the engine's state. */
typedef enum { LAZY_GO_ON, LAZY_DISCARD } LazyAction;
typedef LazyAction (*LazyHook)(void *context, bool reached);
void session_lazy_hook(Rec *rec, LazyHook hook, void *context);
/* Whether the last build was abandoned, with nothing written, because the 8-bit document opened the file of a package that needs a
 * Unicode engine (CoreConfig.kind_from_files): the caller makes it again as a Unicode document (core.c). */
bool session_wants_unicode(const Rec *rec);
/* The files the session's last build left beside its PDF (\openout ...), taken out of it (core.c's switch of kind), and given to the
 * session that follows it, so that its next build removes those it neither writes nor reads, as a cold run leaves them out */
void session_take_written(Rec *rec, char ***names, size_t *count);
void session_add_written(Rec *rec, char **names, size_t count);
/* At the start of a process, before its first build: the files the document's builds wrote in an earlier process, whatever the
 * document's kind was then (session.c, "the files the document's builds wrote"), become this session's to remove when a build does
 * not write them again */
void session_outputs_adopt(Rec *rec);
/* The document's list of the page files `nutex serve` wrote (pagefiles.c) in the cache directory, keyed by the document's names as
 * the list of the files its builds wrote is: pages-<hash>.txt, a new string. NULL when sessions are off. */
char *session_pages_list_path(const Rec *rec);
void session_lazy_target(Rec *rec, long pages);
bool session_lazy_discarded(const Rec *rec);
/* The pages the state has shipped: in the build in progress so far, else the kept build's. */
long session_pages(const Rec *rec);
void session_sync_request(Rec *R, const char *request, bool in_build);   /* sync.c: a `sync` request of `nutex serve` (5.90) */
/* The status the build in progress would have if it ended now (0, or 1 after an error). */
int session_status_now(const Rec *rec);
/* The transcript of the build in progress so far, and the file and line it has read to (NULL: not a file). */
void session_transcript_now(const Rec *rec, const uint8_t **data, size_t *length);
const char *session_place_now(const Rec *rec, long *line);
/* The pages shown changed during a build: the pages of the new range shipped so far that differ from what the client has are sent. */
void session_view_sync(Rec *rec);

#endif
