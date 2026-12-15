/* The far store (docs/tex-core-roadmap.md 5.87): immutable records of data that left RAM because no build is likely to need it soon,
 * read back when one does.
 *
 * A record is written once and never changed; what refers to it holds a StoreRef: which file, where, how long, and a checksum of its
 * bytes. The files are the process's own append-only file (made in the cache directory and unlinked at once, so that it can never be
 * found again by another process, and goes when this one ends) and the far sections of saved sessions this process loaded (kept open:
 * a session saved since replaces the name, not the file this process reads). A record is only ever read by the process that holds the
 * reference to it, made when the record was written or when the session holding it was loaded.
 *
 * The checksum is not an identity and authorises nothing: what the record is, is decided by the reference held, which came from
 * writing those bytes. The checksum only finds a record damaged on disk or a reference that is not the record's; such a read fails
 * (store_get says why) and the store is marked broken (store_broken): the caller must not use the data, and the session drops what
 * refers to the store and builds again from the start.
 *
 * Process state outside cells (record.c's list): the files, their lengths and live bytes, the broken flag. Single-threaded except
 * store_get, which only reads (pread) and may run in a session writer's child. */
#ifndef NUTEX_TEX_STORE_H
#define NUTEX_TEX_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t off;               /* where the record's header begins in its file */
    uint64_t sum;               /* store_sum of the payload */
    uint32_t len;               /* the payload's length */
    uint16_t file;              /* the file, from 1; 0: no record */
} StoreRef;

/* The largest record (a page's operations are far below it). */
enum { STORE_RECORD_MAX = 1 << 28 };
/* A record's header in its file: "NUFR", the payload's length (4 bytes) and its checksum (8 bytes), little endian. */
enum { STORE_HEADER_BYTES = 16 };

/* Where the process's own file is made (the cache directory; NULL: $TMPDIR, then /tmp). Called before the first store_put. */
void store_set_dir(const char *dir);
/* A new file in the store's directory, unlinked at once (no other process can find it, and it goes with this one), open for reading
 * and writing; `path_out` gets a name for messages. -1 (said) when it cannot be made. */
int store_unlinked_file(const char *what, char **path_out);
/* The checksum of a record's payload (fast, 64 bits: it finds damage, it decides no identity). */
uint64_t store_sum(const uint8_t *data, size_t length);
/* Appends a record to the process's own file. False (said on stderr once) when there is no file to write to or the write failed:
 * the caller keeps its data in RAM. */
bool store_put(const uint8_t *data, size_t length, StoreRef *ref);
/* The payload of a record, verified (header, length, checksum), in a buffer of `ref->len` bytes (+1) the caller frees; NULL with the
 * reason in `why` when it cannot be read or is damaged: the store is then broken. */
uint8_t *store_get(const StoreRef *ref, char *why, size_t why_cap);
/* The record is no longer referred to (its bytes are dead: compaction and the census count them). */
void store_forget(const StoreRef *ref);
/* Copies a record's whole header and payload to `fd` at its current end (a session's far section); false when the record cannot be
 * read or does not verify, or the write fails. `at` is set to the offset it was written at. */
bool store_copy_out(const StoreRef *ref, int fd, uint64_t base, uint64_t *at);
/* A loaded session's far section: the descriptor (taken over: closed by the store), its offset in the file and length; returns the
 * file number for its refs, or 0 (said) when the store's table is full. */
uint16_t store_attach(int fd, const char *path, uint64_t base, uint64_t length);
/* A record is referred to by an item a load made (counted live: a loaded session's file is closed once nothing refers to it). */
void store_live(const StoreRef *ref);
/* While held (a repack: the state that refers to the records is let go of before the one loaded refers to them again), a loaded
 * session's file nothing refers to stays open; released, those still referred to by nothing are closed. */
void store_hold(bool on);
/* Rises whenever a file is closed or another becomes the own file (compaction, reset): references taken before may name another
 * file or a moved record, so a repack encoded before it is not loaded. */
uint64_t store_epoch(void);
/* A loaded session's far section that the load did not keep (it failed): closed. */
void store_detach(uint16_t file);
/* Whether `ref` lies inside the file it names (a loaded session's references are checked with this before they are kept). */
bool store_ref_fits(const StoreRef *ref);
/* A record read back is not what its reader expected (it decodes to another thing): the store is broken. */
void store_refuse(void);
/* A read failed: nothing in the store can be trusted any more. */
bool store_broken(void);
/* After the session dropped everything that referred to the store: every file closed, the flag cleared, a new own file on next put. */
void store_reset(void);
/* Compaction of the process's own file: true when its dead bytes are more than its live ones and more than STORE_COMPACT_MIN. */
bool store_wants_compaction(void);
/* Starts a new own file; records copied with store_move go there; store_compaction_end closes the old one. */
bool store_compaction_begin(void);
bool store_move(StoreRef *ref);
void store_compaction_end(void);

typedef struct {
    uint64_t attached_live;                     /* records in loaded sessions' far sections still referred to */
    uint64_t puts, gets;                        /* records written and read back since the start */
    bool broken;
} StoreStats;
StoreStats store_stats(void);

/* NUTEX_FAULT names (test aids): farcorrupt (a byte of every record written after the first is flipped on disk: reads must refuse
 * it), farstale (a read takes the record written before the one asked for, unchecked: the comparison with a cold build must notice),
 * repackcorrupt (session.c: a byte of a repack's payload is flipped after it is written: the load must refuse it). */
bool store_fault(const char *name);

#endif
