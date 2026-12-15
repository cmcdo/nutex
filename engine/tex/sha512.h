/* SHA-512 (FIPS 180-4), for the checksums and the signature of the TeX Live packages NuTeX fetches (texlive.c, openpgp.c). */
#ifndef NUTEX_TEX_SHA512_H
#define NUTEX_TEX_SHA512_H

#include <stddef.h>
#include <stdint.h>

#define SHA512_DIGEST_BYTES 64
#define SHA512_HEX_BYTES 129                    /* the digest in lowercase hexadecimal, with its NUL */

typedef struct {
    uint64_t state[8];
    uint64_t length_low;                        /* bytes hashed so far (the length field is 128 bits; the high half is kept) */
    uint64_t length_high;
    uint8_t block[128];
    size_t used;                                /* bytes of `block` filled */
} Sha512;

void sha512_init(Sha512 *h);
void sha512_update(Sha512 *h, const void *data, size_t length);
void sha512_final(Sha512 *h, uint8_t digest[SHA512_DIGEST_BYTES]);
/* The digest of `length` bytes at `data`, as lowercase hexadecimal. */
void sha512_hex(const void *data, size_t length, char hex[SHA512_HEX_BYTES]);
/* `digest` as lowercase hexadecimal. */
void sha512_digest_hex(const uint8_t digest[SHA512_DIGEST_BYTES], char hex[SHA512_HEX_BYTES]);

#endif
