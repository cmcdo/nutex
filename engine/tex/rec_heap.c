/* The recorder's heap (rec_heap.h, docs/tex-core-roadmap.md 5.86).
 *
 * One reservation of address space, never mapped all at once, cut into chunks of RHEAP_CHUNK bytes. A chunk serves one size class:
 * its blocks are handed out from its start (`fresh`), then from a list of the blocks freed in it. The chunks of a class with room
 * are on a list of their own. A chunk whose last block is freed goes on the list of empty chunks, which any class takes before a
 * new chunk; rheap_give_back hands the pages of empty chunks back to the system (MADV_DONTNEED: they read as zeros after, and are
 * mapped again when used). What a chunk is and holds is kept apart from it (Chunk), so that a chunk given back holds no page.
 *
 * A block larger than RHEAP_SMALL_MAX comes from malloc: there are few, and they span pages of their own. */
#define _DEFAULT_SOURCE
#include "rec_heap.h"
#include "xalloc.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#include <sanitizer/lsan_interface.h>
#define RHEAP_POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define RHEAP_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#else
#define RHEAP_POISON(p, n) ((void)(p), (void)(n))
#define RHEAP_UNPOISON(p, n) ((void)(p), (void)(n))
#endif

enum {
    RHEAP_CHUNK = 64 * 1024,
    RHEAP_SMALL_MAX = 8192,
    RHEAP_CLASSES = 36,         /* 16 to 256 by 16, then four to each doubling up to RHEAP_SMALL_MAX */
};
/* The reservation: the recorder of a document never holds this much (a 2,586-page thesis holds about 2 GB of bodies). Valgrind
 * refuses a reservation this large: a binary for Callgrind is built with a smaller one (-DRHEAP_RESERVE_BYTES, tools/bench). */
#ifndef RHEAP_RESERVE_BYTES
#define RHEAP_RESERVE_BYTES ((size_t)64 << 30)
#endif
#define RHEAP_CHUNKS (RHEAP_RESERVE_BYTES / RHEAP_CHUNK)

enum { CHUNK_UNUSED, CHUNK_ACTIVE, CHUNK_EMPTY, CHUNK_GIVEN };

/* A chunk: its class, the blocks in use, the first block never handed out (its offset) and the list of freed blocks (the offset of
 * the first plus one; each freed block holds the next's the same way), the list it is on (chunk numbers plus one). */
typedef struct {
    uint32_t next, prev;
    uint32_t free_head;
    uint32_t fresh;
    uint16_t used;
    uint8_t cls;
    uint8_t state;
    bool listed;                /* on its class's list of chunks with room */
} Chunk;

typedef struct {
    uint8_t *base;              /* NULL: not made yet */
    Chunk *chunks;              /* (for the chunks below top; room for cap) */
    size_t top, cap;            /* chunks below top have been used */
    uint32_t room[RHEAP_CLASSES];       /* per class, the first chunk with room, plus one */
    uint32_t empty, given;      /* the empty chunks whose pages are held, those given back (lists, plus one) */
    size_t nempty, ngiven, nused;
    size_t bytes_used;
} Heap;

static Heap heap;
static uint32_t class_size[RHEAP_CLASSES];
static _Thread_local bool heap_owner;

static void heap_fatal(const char *what) {
    fprintf(stderr, "NuTeX: the recorder's heap: %s\n", what);
    abort();
}

void rheap_init(void) {
    if (heap.base != NULL) {
        heap_owner = true;
        return;
    }
    /* address space only: a chunk is made readable and writable when it is first used (chunk_take) */
    void *base = mmap(NULL, RHEAP_RESERVE_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "NuTeX: reserving the recorder's heap: %s\n", strerror(errno));
        exit(2);
    }
    heap.base = base;
#if defined(__SANITIZE_ADDRESS__)
    __lsan_register_root_region(base, RHEAP_RESERVE_BYTES);    /* (the blocks here hold pointers to malloc's: the leak check reads them) */
#endif
    uint32_t k = 0;
    for (uint32_t size = 16; size <= 256; size += 16) {
        class_size[k] = size;
        k += 1;
    }
    for (uint32_t power = 256; power < RHEAP_SMALL_MAX; power *= 2) {
        for (uint32_t step = 1; step <= 4; ++step) {
            class_size[k] = power + power / 4 * step;
            k += 1;
        }
    }
    if (k != RHEAP_CLASSES || class_size[RHEAP_CLASSES - 1] != RHEAP_SMALL_MAX) {
        heap_fatal("its size classes are wrong");
    }
    heap_owner = true;
}

static uint32_t class_of(size_t bytes) {
    if (bytes <= 256) {
        if (bytes == 0) {
            return 0;
        }
        return (uint32_t)((bytes + 15) / 16 - 1);
    }
    uint32_t k = 16;
    while (class_size[k] < bytes) {
        k += 1;
    }
    return k;
}

static void list_remove(uint32_t *head, uint32_t index) {
    Chunk *c = &heap.chunks[index];
    if (c->prev != 0) {
        heap.chunks[c->prev - 1].next = c->next;
    } else {
        *head = c->next;
    }
    if (c->next != 0) {
        heap.chunks[c->next - 1].prev = c->prev;
    }
    c->next = 0;
    c->prev = 0;
}

static void list_push(uint32_t *head, uint32_t index) {
    Chunk *c = &heap.chunks[index];
    c->prev = 0;
    c->next = *head;
    if (*head != 0) {
        heap.chunks[*head - 1].prev = index + 1;
    }
    *head = index + 1;
}

/* A chunk for class `cls`: an empty one whose pages are held, else one given back, else a new one. */
static uint32_t chunk_take(uint32_t cls) {
    uint32_t index = 0;
    if (heap.empty != 0) {
        index = heap.empty - 1;
        list_remove(&heap.empty, index);
        heap.nempty -= 1;
    } else if (heap.given != 0) {
        index = heap.given - 1;
        list_remove(&heap.given, index);
        heap.ngiven -= 1;
    } else {
        if (heap.top >= RHEAP_CHUNKS) {
            heap_fatal("its reservation is used up");
        }
        heap.chunks = xgrow(heap.chunks, &heap.cap, heap.top + 1, sizeof *heap.chunks, 256);
        index = (uint32_t)heap.top;
        uint8_t *chunk = heap.base + (size_t)index * RHEAP_CHUNK;
        if (mprotect(chunk, RHEAP_CHUNK, PROT_READ | PROT_WRITE) != 0) {
            fprintf(stderr, "NuTeX: a chunk of the recorder's heap: %s\n", strerror(errno));
            exit(2);
        }
        heap.top += 1;
    }
    RHEAP_POISON(heap.base + (size_t)index * RHEAP_CHUNK, RHEAP_CHUNK);
    Chunk *c = &heap.chunks[index];
    c->cls = (uint8_t)cls;
    c->state = CHUNK_ACTIVE;
    c->used = 0;
    c->free_head = 0;
    c->fresh = 0;
    c->listed = false;
    heap.nused += 1;
    return index;
}

static void *small_alloc(size_t bytes) {
    uint32_t cls = class_of(bytes);
    uint32_t size = class_size[cls];
    if (heap.room[cls] == 0) {
        uint32_t index = chunk_take(cls);
        list_push(&heap.room[cls], index);
        heap.chunks[index].listed = true;
    }
    uint32_t index = heap.room[cls] - 1;
    Chunk *c = &heap.chunks[index];
    uint8_t *chunk = heap.base + (size_t)index * RHEAP_CHUNK;
    uint8_t *block = NULL;
    if (c->free_head != 0) {
        block = chunk + (c->free_head - 1);
        RHEAP_UNPOISON(block, size);
        uint32_t next = 0;
        memcpy(&next, block, sizeof next);
        c->free_head = next;
    } else {
        block = chunk + c->fresh;
        RHEAP_UNPOISON(block, size);
        c->fresh += size;
    }
    c->used += 1;
    if (c->free_head == 0 && c->fresh + size > RHEAP_CHUNK) {
        list_remove(&heap.room[cls], index);
        c->listed = false;
    }
    heap.bytes_used += size;
    RHEAP_POISON(block + bytes, size - bytes);
    return block;
}

static bool in_heap(const void *p) {
    const uint8_t *b = p;
    return heap.base != NULL && b >= heap.base && b < heap.base + RHEAP_RESERVE_BYTES;
}

/* The chunk of block p of the heap, checked: a pointer that is not a block in use is a fault of the caller. */
static uint32_t chunk_of(const void *p) {
    size_t offset = (size_t)((const uint8_t *)p - heap.base);
    uint32_t index = (uint32_t)(offset / RHEAP_CHUNK);
    const Chunk *c = &heap.chunks[index];
    if (index >= heap.top || c->state != CHUNK_ACTIVE || (offset % RHEAP_CHUNK) % class_size[c->cls] != 0) {
        heap_fatal("a pointer that is not one of its blocks was freed");
    }
    return index;
}

void *rheap_alloc(size_t bytes) {
    if (!heap_owner || bytes > RHEAP_SMALL_MAX) {
        return xmalloc(bytes);
    }
    return small_alloc(bytes);
}

void *rheap_zalloc(size_t bytes) {
    if (!heap_owner || bytes > RHEAP_SMALL_MAX) {
        return xcalloc(1, bytes);
    }
    void *p = small_alloc(bytes);
    memset(p, 0, bytes);
    return p;
}

void rheap_free(void *p) {
    if (p == NULL) {
        return;
    }
    if (!in_heap(p)) {
        free(p);
        return;
    }
    if (!heap_owner) {
        heap_fatal("a block was freed on another thread");
    }
    uint32_t index = chunk_of(p);
    Chunk *c = &heap.chunks[index];
    uint32_t cls = c->cls;
    uint32_t size = class_size[cls];
    uint8_t *chunk = heap.base + (size_t)index * RHEAP_CHUNK;
    uint8_t *block = p;
    RHEAP_UNPOISON(block, size);
    uint32_t next = c->free_head;
    memcpy(block, &next, sizeof next);
    RHEAP_POISON(block, size);
    c->free_head = (uint32_t)(block - chunk) + 1;
    c->used -= 1;
    heap.bytes_used -= size;
    if (c->used == 0) {
        if (c->listed) {
            list_remove(&heap.room[cls], index);
            c->listed = false;
        }
        c->state = CHUNK_EMPTY;
        list_push(&heap.empty, index);
        heap.nempty += 1;
        heap.nused -= 1;
        return;
    }
    if (!c->listed) {
        list_push(&heap.room[cls], index);
        c->listed = true;
    }
}

void *rheap_realloc(void *p, size_t bytes) {
    if (p == NULL) {
        return rheap_alloc(bytes);
    }
    if (!in_heap(p)) {
        return xrealloc(p, bytes);
    }
    uint32_t index = chunk_of(p);
    uint32_t size = class_size[heap.chunks[index].cls];
    if (bytes <= RHEAP_SMALL_MAX && class_of(bytes) == heap.chunks[index].cls) {
        RHEAP_UNPOISON(p, size);
        RHEAP_POISON((uint8_t *)p + bytes, size - bytes);
        return p;
    }
    void *q = rheap_alloc(bytes);
    RHEAP_UNPOISON(p, size);                /* (the size it was asked for is not kept: the whole block is read) */
    size_t keep = size;
    if (bytes < keep) {
        keep = bytes;
    }
    memcpy(q, p, keep);
    rheap_free(p);
    return q;
}

bool rheap_give_back(size_t max_chunks) {
    if (heap.base == NULL || !heap_owner) {
        return true;
    }
    size_t done = 0;
    while (heap.empty != 0 && done < max_chunks) {
        uint32_t index = heap.empty - 1;
        list_remove(&heap.empty, index);
        heap.nempty -= 1;
        uint8_t *chunk = heap.base + (size_t)index * RHEAP_CHUNK;
        RHEAP_UNPOISON(chunk, RHEAP_CHUNK);
        if (madvise(chunk, RHEAP_CHUNK, MADV_DONTNEED) != 0) {
            fprintf(stderr, "NuTeX: giving back a chunk of the recorder's heap: %s\n", strerror(errno));
        }
        RHEAP_POISON(chunk, RHEAP_CHUNK);
        heap.chunks[index].state = CHUNK_GIVEN;
        list_push(&heap.given, index);
        heap.ngiven += 1;
        done += 1;
    }
    return heap.empty == 0;
}

RheapStats rheap_stats(void) {
    RheapStats st = {heap.nused, heap.nempty, heap.ngiven, heap.bytes_used};
    return st;
}
