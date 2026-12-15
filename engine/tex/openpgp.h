/* The check of the TeX Live catalogue's signature (openpgp.c): an OpenPGP v4 RSA signature with SHA-512, made by the TeX Live
 * key, whose public RSA keys are built into the binary. */
#ifndef NUTEX_TEX_OPENPGP_H
#define NUTEX_TEX_OPENPGP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* True when `signature` (an ASCII-armored detached signature, as texlive.tlpdb.sha512.asc is) is a valid signature of the `length`
 * bytes at `data` by the TeX Live key. False otherwise, with the reason in `why`. */
bool openpgp_verify_texlive(const uint8_t *data, size_t length, const uint8_t *signature, size_t signature_length, char *why,
                            size_t why_size);

#endif
