/* Reading a .tar.xz archive: liblzma (one of the libraries NuTeX links, AGENTS.md) decompresses it in pieces, and a tar reader
 * takes the pieces as they come, so that an archive of any size needs a fixed amount of memory.
 *
 * The tar reader knows the POSIX ustar header (with its prefix), GNU's long names and long links ('L', 'K') and base-256 sizes, and
 * pax extended headers ('x': path, linkpath, size, mtime; 'g' is read and ignored). Each header's checksum is checked. A member of any
 * other kind (a device, a FIFO, a sparse file, ...) is an error: TeX Live's archives hold files, directories and a few links. */
#define _POSIX_C_SOURCE 200809L
#include "tarxz.h"
#include "xalloc.h"

#include <errno.h>
#include <fcntl.h>
#include <lzma.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    BLOCK = 512,
    NAME_MAX_BYTES = 4096,          /* a member's name or link, at most */
    PAX_MAX_BYTES = 64 * 1024,      /* a pax header's records, at most */
    READ_CHUNK = 64 * 1024,
    LZMA_MEMORY_LIMIT = 256u * 1024 * 1024
};

typedef enum { PHASE_HEADER, PHASE_DATA, PHASE_META, PHASE_END } Phase;
typedef enum { META_LONG_NAME, META_LONG_LINK, META_PAX, META_PAX_GLOBAL } MetaKind;

typedef struct {
    const TarSink *sink;
    Phase phase;
    uint8_t header[BLOCK];
    size_t header_used;
    /* the member whose data comes now */
    TarMember member;
    char name[NAME_MAX_BYTES + 1];
    char link[NAME_MAX_BYTES + 1];
    uint64_t data_left;             /* of the member's data */
    uint64_t pad_left;              /* bytes after the data up to the next block */
    int fd;                         /* the sink's descriptor, or -1 when the data is skipped */
    bool write_failed;
    /* GNU long names and pax records, for the next member */
    MetaKind meta_kind;
    char *meta;
    size_t meta_used;
    size_t meta_size;
    char next_name[NAME_MAX_BYTES + 1];
    char next_link[NAME_MAX_BYTES + 1];
    bool has_next_name;
    bool has_next_link;
    bool has_next_size;
    uint64_t next_size;
    bool has_next_mtime;
    int64_t next_mtime;
    int zero_blocks;
    char *why;
    size_t why_size;
} Reader;

/* An octal number of a header field (spaces and NULs around it allowed), or GNU's base-256 form (the high bit of the first byte).
 * False when it is neither. */
static bool header_number(const uint8_t *field, size_t length, uint64_t *out) {
    uint64_t value = 0;
    if (field[0] & 0x80) {
        if (field[0] != 0x80) {
            return false;               /* a negative number, or one beyond 64 bits */
        }
        for (size_t i = 1; i < length; ++i) {
            if (value >> 56) {
                return false;
            }
            value = (value << 8) | field[i];
        }
        *out = value;
        return true;
    }
    size_t i = 0;
    while (i < length && (field[i] == ' ' || field[i] == 0)) {
        i += 1;
    }
    bool digits = false;
    while (i < length && field[i] >= '0' && field[i] <= '7') {
        if (value >> 60) {
            return false;
        }
        value = value * 8 + (uint64_t)(field[i] - '0');
        digits = true;
        i += 1;
    }
    while (i < length) {
        if (field[i] != ' ' && field[i] != 0) {
            return false;
        }
        i += 1;
    }
    if (!digits) {
        value = 0;
    }
    *out = value;
    return true;
}

static void copy_field(char *out, const uint8_t *field, size_t length) {
    size_t n = 0;
    while (n < length && field[n] != 0) {
        n += 1;
    }
    memcpy(out, field, n);
    out[n] = 0;
}

static bool fail(Reader *r, const char *text) {
    snprintf(r->why, r->why_size, "%s", text);
    return false;
}

/* The pax records "LENGTH KEY=VALUE\n" of r->meta: path, linkpath, size and mtime are kept for the next member. */
static bool read_pax(Reader *r) {
    size_t at = 0;
    while (at < r->meta_used) {
        size_t record_length = 0;
        size_t i = at;
        while (i < r->meta_used && r->meta[i] >= '0' && r->meta[i] <= '9') {
            record_length = record_length * 10 + (size_t)(r->meta[i] - '0');
            if (record_length > PAX_MAX_BYTES) {
                return fail(r, "a pax record is too long");
            }
            i += 1;
        }
        if (i >= r->meta_used || r->meta[i] != ' ' || record_length == 0 || record_length > r->meta_used - at) {
            if (r->meta[at] == 0) {
                break;                  /* (the zeros that fill the last block) */
            }
            return fail(r, "a pax record is malformed");
        }
        const char *key = r->meta + i + 1;
        const char *end = r->meta + at + record_length - 1;    /* the newline */
        if (*end != '\n') {
            return fail(r, "a pax record does not end with a newline");
        }
        const char *equals = memchr(key, '=', (size_t)(end - key));
        if (equals == NULL) {
            return fail(r, "a pax record has no '='");
        }
        size_t key_length = (size_t)(equals - key);
        const char *value = equals + 1;
        size_t value_length = (size_t)(end - value);
        if (key_length == 4 && memcmp(key, "path", 4) == 0) {
            if (value_length > NAME_MAX_BYTES) {
                return fail(r, "a pax path is longer than 4,096 bytes");
            }
            memcpy(r->next_name, value, value_length);
            r->next_name[value_length] = 0;
            r->has_next_name = true;
        } else if (key_length == 8 && memcmp(key, "linkpath", 8) == 0) {
            if (value_length > NAME_MAX_BYTES) {
                return fail(r, "a pax link path is longer than 4,096 bytes");
            }
            memcpy(r->next_link, value, value_length);
            r->next_link[value_length] = 0;
            r->has_next_link = true;
        } else if (key_length == 4 && memcmp(key, "size", 4) == 0) {
            uint64_t size = 0;
            for (size_t k = 0; k < value_length; ++k) {
                if (value[k] < '0' || value[k] > '9' || (size >> 59) != 0) {
                    return fail(r, "a pax size is not a number");
                }
                size = size * 10 + (uint64_t)(value[k] - '0');
            }
            r->next_size = size;
            r->has_next_size = true;
        } else if (key_length == 5 && memcmp(key, "mtime", 5) == 0) {
            int64_t seconds = 0;
            for (size_t k = 0; k < value_length && value[k] != '.'; ++k) {
                if (value[k] < '0' || value[k] > '9' || seconds > (INT64_MAX / 10 - 10)) {
                    return fail(r, "a pax mtime is not a number");
                }
                seconds = seconds * 10 + (value[k] - '0');
            }
            r->next_mtime = seconds;
            r->has_next_mtime = true;
        }
        at += record_length;
    }
    return true;
}

/* The end of a GNU long name or link, or of a pax header: what it says is kept for the next member. */
static bool meta_done(Reader *r) {
    if (r->meta_kind == META_LONG_NAME || r->meta_kind == META_LONG_LINK) {
        size_t n = 0;
        while (n < r->meta_used && r->meta[n] != 0) {
            n += 1;
        }
        if (n > NAME_MAX_BYTES) {
            return fail(r, "a long name is longer than 4,096 bytes");
        }
        if (r->meta_kind == META_LONG_NAME) {
            memcpy(r->next_name, r->meta, n);
            r->next_name[n] = 0;
            r->has_next_name = true;
        } else {
            memcpy(r->next_link, r->meta, n);
            r->next_link[n] = 0;
            r->has_next_link = true;
        }
        return true;
    }
    if (r->meta_kind == META_PAX) {
        return read_pax(r);
    }
    return true;                        /* META_PAX_GLOBAL: nothing NuTeX needs */
}

/* A complete header block. */
static bool take_header(Reader *r) {
    const uint8_t *h = r->header;
    bool zero = true;
    for (size_t i = 0; i < BLOCK; ++i) {
        if (h[i] != 0) {
            zero = false;
            break;
        }
    }
    if (zero) {
        r->zero_blocks += 1;
        if (r->zero_blocks == 2) {
            r->phase = PHASE_END;
        }
        return true;
    }
    if (r->zero_blocks != 0) {
        return fail(r, "a header follows an empty block");
    }
    uint64_t stored = 0;
    if (!header_number(h + 148, 8, &stored)) {
        return fail(r, "a header's checksum is not a number");
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < BLOCK; ++i) {
        if (i >= 148 && i < 156) {
            sum += ' ';
        } else {
            sum += h[i];
        }
    }
    if (sum != stored) {
        return fail(r, "a header's checksum is wrong (the archive is corrupt)");
    }
    uint64_t size = 0;
    if (!header_number(h + 124, 12, &size)) {
        return fail(r, "a header's size is not a number");
    }
    uint64_t mode = 0;
    if (!header_number(h + 100, 8, &mode)) {
        return fail(r, "a header's mode is not a number");
    }
    uint64_t mtime = 0;
    if (!header_number(h + 136, 12, &mtime)) {
        return fail(r, "a header's time is not a number");
    }
    char type = (char)h[156];
    if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
        if (size > PAX_MAX_BYTES) {
            return fail(r, "a long name or pax header is longer than 64 KiB");
        }
        if (type == 'L') {
            r->meta_kind = META_LONG_NAME;
        } else if (type == 'K') {
            r->meta_kind = META_LONG_LINK;
        } else if (type == 'x') {
            r->meta_kind = META_PAX;
        } else {
            r->meta_kind = META_PAX_GLOBAL;
        }
        if (r->meta_size < size + 1) {
            r->meta = xrealloc(r->meta, size + 1);
            r->meta_size = size + 1;
        }
        r->meta_used = 0;
        r->data_left = size;
        r->pad_left = (BLOCK - size % BLOCK) % BLOCK;
        r->phase = PHASE_META;
        if (size == 0) {
            if (!meta_done(r)) {
                return false;
            }
            r->phase = PHASE_HEADER;
        }
        return true;
    }
    /* a member: its name, from the pax record or long name before it, else from the header (with the ustar prefix) */
    if (r->has_next_name) {
        memcpy(r->name, r->next_name, strlen(r->next_name) + 1);
    } else {
        char base[101];
        char prefix[156];
        copy_field(base, h, 100);
        prefix[0] = 0;
        if (memcmp(h + 257, "ustar", 5) == 0) {
            copy_field(prefix, h + 345, 155);
        }
        if (prefix[0] != 0) {
            snprintf(r->name, sizeof r->name, "%s/%s", prefix, base);
        } else {
            snprintf(r->name, sizeof r->name, "%s", base);
        }
    }
    if (r->has_next_link) {
        memcpy(r->link, r->next_link, strlen(r->next_link) + 1);
    } else {
        copy_field(r->link, h + 157, 100);
    }
    if (r->has_next_size) {
        size = r->next_size;
    }
    if (r->has_next_mtime) {
        mtime = (uint64_t)r->next_mtime;
    }
    r->has_next_name = false;
    r->has_next_link = false;
    r->has_next_size = false;
    r->has_next_mtime = false;
    TarMember *m = &r->member;
    m->name = r->name;
    m->link = r->link;
    m->mode = (uint32_t)(mode & 07777);
    m->mtime = (int64_t)mtime;
    m->size = 0;
    if (type == '0' || type == 0 || type == '7') {
        m->kind = TAR_FILE;
        m->size = size;
    } else if (type == '5') {
        m->kind = TAR_DIRECTORY;
        size = 0;
    } else if (type == '2') {
        m->kind = TAR_SYMLINK;
        size = 0;
    } else if (type == '1') {
        m->kind = TAR_HARDLINK;
        size = 0;
    } else {
        snprintf(r->why, r->why_size, "the member %.300s is of a kind NuTeX does not extract (tar type '%c')", r->name, type);
        return false;
    }
    r->fd = -1;
    r->write_failed = false;
    int wanted = r->sink->begin(r->sink->context, m, &r->fd, r->why, r->why_size);
    if (wanted < 0) {
        return false;
    }
    if (wanted == 0) {
        r->fd = -1;
    }
    r->data_left = size;
    r->pad_left = (BLOCK - size % BLOCK) % BLOCK;
    r->phase = PHASE_DATA;
    if (size == 0) {
        r->phase = PHASE_HEADER;
        if (wanted == 1) {
            return r->sink->end(r->sink->context, m, r->fd, true, r->why, r->why_size);
        }
    }
    return true;
}

static bool write_all(int fd, const uint8_t *data, size_t length) {
    while (length > 0) {
        ssize_t written = write(fd, data, length);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        data += written;
        length -= (size_t)written;
    }
    return true;
}

/* Takes `length` decompressed bytes. */
static bool consume(Reader *r, const uint8_t *data, size_t length) {
    while (length > 0) {
        if (r->phase == PHASE_END) {
            return true;                /* (what follows the end of the archive is zeros, the record's padding) */
        }
        if (r->phase == PHASE_HEADER) {
            size_t take = BLOCK - r->header_used;
            if (take > length) {
                take = length;
            }
            memcpy(r->header + r->header_used, data, take);
            r->header_used += take;
            data += take;
            length -= take;
            if (r->header_used == BLOCK) {
                r->header_used = 0;
                if (!take_header(r)) {
                    return false;
                }
            }
            continue;
        }
        if (r->data_left > 0) {
            size_t take = length;
            if ((uint64_t)take > r->data_left) {
                take = (size_t)r->data_left;
            }
            if (r->phase == PHASE_META) {
                memcpy(r->meta + r->meta_used, data, take);
                r->meta_used += take;
            } else if (r->fd >= 0 && !r->write_failed) {
                if (!write_all(r->fd, data, take)) {
                    r->write_failed = true;
                    snprintf(r->why, r->why_size, "writing %.300s: %s", r->member.name, strerror(errno));
                }
            }
            data += take;
            length -= take;
            r->data_left -= take;
        }
        if (r->data_left == 0) {
            size_t take = length;
            if ((uint64_t)take > r->pad_left) {
                take = (size_t)r->pad_left;
            }
            data += take;
            length -= take;
            r->pad_left -= take;
            if (r->pad_left == 0) {
                if (r->phase == PHASE_META) {
                    r->meta[r->meta_used] = 0;
                    if (!meta_done(r)) {
                        return false;
                    }
                } else if (r->fd >= 0) {
                    bool ok = !r->write_failed;
                    int fd = r->fd;
                    r->fd = -1;
                    if (!r->sink->end(r->sink->context, &r->member, fd, ok, r->why, r->why_size)) {
                        return false;
                    }
                    if (!ok) {
                        return false;
                    }
                }
                r->phase = PHASE_HEADER;
            }
        }
    }
    return true;
}

bool tarxz_read(const char *path, uint64_t max_output, const TarSink *sink, char *why, size_t why_size) {
    int in = open(path, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        snprintf(why, why_size, "cannot open %.300s: %s", path, strerror(errno));
        return false;
    }
    lzma_stream stream = LZMA_STREAM_INIT;
    lzma_ret started = lzma_stream_decoder(&stream, LZMA_MEMORY_LIMIT, LZMA_CONCATENATED);
    if (started != LZMA_OK) {
        snprintf(why, why_size, "liblzma cannot start (error %d)", (int)started);
        close(in);
        return false;
    }
    Reader *r = xcalloc(1, sizeof *r);
    r->sink = sink;
    r->phase = PHASE_HEADER;
    r->fd = -1;
    r->why = why;
    r->why_size = why_size;
    uint8_t *input = xmalloc(READ_CHUNK);
    uint8_t *output = xmalloc(READ_CHUNK);
    uint64_t produced = 0;
    bool ok = true;
    bool input_done = false;
    for (;;) {
        if (stream.avail_in == 0 && !input_done) {
            ssize_t got = read(in, input, READ_CHUNK);
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                snprintf(why, why_size, "reading %.300s: %s", path, strerror(errno));
                ok = false;
                break;
            }
            stream.next_in = input;
            stream.avail_in = (size_t)got;
            if (got == 0) {
                input_done = true;
            }
        }
        stream.next_out = output;
        stream.avail_out = READ_CHUNK;
        lzma_action action = LZMA_RUN;
        if (input_done) {
            action = LZMA_FINISH;
        }
        lzma_ret status = lzma_code(&stream, action);
        size_t made = READ_CHUNK - stream.avail_out;
        produced += made;
        if (produced > max_output) {
            snprintf(why, why_size, "the archive decompresses to more than the %llu bytes allowed", (unsigned long long)max_output);
            ok = false;
            break;
        }
        if (made > 0 && !consume(r, output, made)) {
            ok = false;
            break;
        }
        if (status == LZMA_STREAM_END) {
            break;
        }
        if (status != LZMA_OK) {
            if (status == LZMA_MEMLIMIT_ERROR) {
                snprintf(why, why_size, "the archive needs more than %u MiB to decompress", LZMA_MEMORY_LIMIT / (1024 * 1024));
            } else {
                snprintf(why, why_size, "the archive is not valid xz data (liblzma error %d)", (int)status);
            }
            ok = false;
            break;
        }
        if (input_done && made == 0 && stream.avail_in == 0) {
            snprintf(why, why_size, "the archive's xz data ends too soon");
            ok = false;
            break;
        }
    }
    if (ok && r->phase != PHASE_END && !(r->phase == PHASE_HEADER && r->header_used == 0 && r->zero_blocks >= 1)) {
        snprintf(why, why_size, "the archive's tar data ends in the middle of a member");
        ok = false;
    }
    if (r->fd >= 0) {
        char ignored[64];
        /* (an error already stopped the reading: the descriptor is closed and the member given up, whatever end says) */
        if (!sink->end(sink->context, &r->member, r->fd, false, ignored, sizeof ignored)) {
            ok = false;
        }
    }
    lzma_end(&stream);
    if (close(in) != 0 && ok) {
        snprintf(why, why_size, "closing %.300s: %s", path, strerror(errno));
        ok = false;
    }
    free(input);
    free(output);
    free(r->meta);
    free(r);
    return ok;
}

bool xz_decompress(const uint8_t *data, size_t length, uint64_t max_output, StrBuf *out, char *why, size_t why_size) {
    lzma_stream stream = LZMA_STREAM_INIT;
    lzma_ret started = lzma_stream_decoder(&stream, LZMA_MEMORY_LIMIT, LZMA_CONCATENATED);
    if (started != LZMA_OK) {
        snprintf(why, why_size, "liblzma cannot start (error %d)", (int)started);
        return false;
    }
    stream.next_in = data;
    stream.avail_in = length;
    uint8_t *chunk = xmalloc(READ_CHUNK);
    uint64_t produced = 0;
    bool ok = true;
    for (;;) {
        stream.next_out = chunk;
        stream.avail_out = READ_CHUNK;
        lzma_ret status = lzma_code(&stream, LZMA_FINISH);
        size_t made = READ_CHUNK - stream.avail_out;
        produced += made;
        if (produced > max_output) {
            snprintf(why, why_size, "the xz data decompresses to more than the %llu bytes allowed", (unsigned long long)max_output);
            ok = false;
            break;
        }
        strbuf_append_bytes(out, chunk, made);
        if (status == LZMA_STREAM_END) {
            break;
        }
        if (status != LZMA_OK) {
            snprintf(why, why_size, "the data is not valid xz data (liblzma error %d)", (int)status);
            ok = false;
            break;
        }
        if (made == 0 && stream.avail_in == 0) {
            snprintf(why, why_size, "the xz data ends too soon");
            ok = false;
            break;
        }
    }
    lzma_end(&stream);
    free(chunk);
    return ok;
}
