/* The check of the TeX Live catalogue's signature (RFC 4880: a v4 signature packet, RSA with EMSA-PKCS1-v1_5 and SHA-512).
 *
 * TeX Live signs texlive.tlpdb.sha512, the checksum of its catalogue, with the signing subkey of the "TeX Live Distribution
 * <tex-live@tug.org>" key (fingerprint C78B 82D8 C795 12F7 9CC0  D7C8 0D5E 5D91 06BA B6BC, https://tug.org/texlive/gpg.html).
 * The public RSA keys of that key are below, copied from https://tug.org/texlive/files/texlive.asc by tools/texlive_key.py: they are
 * the trust anchor, so a mirror cannot hand out a catalogue of its own. The binding signatures and expiry dates of the key are not
 * checked; a new subkey of TeX Live's needs a new entry here.
 *
 * Only what a signature of TeX Live's needs is read: one v4 signature packet and nothing after it, a signature of a binary (0x00) or
 * canonical text (0x01) document, RSA, SHA-512, with a creation time. Anything else is refused with the reason, and so is a
 * signature with a critical hashed subpacket that is not understood or that has expired. Nothing that the signature does not cover
 * (the unhashed subpackets) is trusted: an issuer there only chooses the key to check with. The encoded message is compared whole
 * with the one EMSA-PKCS1-v1_5 gives, so no lenient padding parse is there to forge. The arithmetic is a plain modular
 * exponentiation over 32-bit limbs (e = 65537: seventeen multiplications), fast enough for one signature per catalogue.
 * tests/test_crypto.py checks all of it with keys of its own, through tests/core_unit/crypto_check.c. */
#include "openpgp.h"
#include "sha512.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *fingerprint;    /* v4, uppercase hexadecimal: its last 16 digits are the key id a signature names */
    const char *modulus;        /* hexadecimal */
    uint32_t exponent;
} RsaKey;

static const RsaKey TEXLIVE_KEYS[] = {
    {   /* the signing subkey (rsa2048, 2016-03-19) */
        "D8F2F86057A857E42A88106A4CE1877E19438C70",
        "bfa27b1f530a633a33732c7943b1c6070c4ed67c3f0a0f29318b715036a1c9eb89f75fb1da3577ab2854f8e19b51ea03c05d520da8e18b5fbafc5fbc"
        "94a85d2512186629aed26dacbe5595c783a074375ad1585b8317a7e3e7a580bcd7c9b5c7ae774fdc3ccace52bf5d17a62acbeef95695096c44b113a615"
        "a3f074935ad2c5db8737eb731d6e73754a0268629bc78531cf27a317219e1c1f5de9585b00b294b7d68007f044b5687de7864c86e05374582238be6650"
        "5857f19a6ba11002e9927e48513353cf9a54cff4dc7921960da87852af6d1e7da102cdb39d4cc418c65d597580b607deb8be82e696344bd22a611c233b"
        "4b46266458618596360b8606e1",
        65537
    },
    {   /* the primary key (rsa2048, 2016-03-19, signing and certification) */
        "C78B82D8C79512F79CC0D7C80D5E5D9106BAB6BC",
        "f0f9dd70fdbd8229a59344b8041e81a9d683f5b4f2fbeb65006a7372b6714649fd048bdf387625f1463f47124a18268824d932806c0ba466225f2d00ab"
        "585901eded7886d283bc260c85697c64e20d70067067924b598d0a7ca467ea98db06489082adb61561c996dfe1db57303a07fbd8de2514c98e784ae923"
        "4cec93e5aade8fd640462c2c056484f47019cd8e2b45f5b47e61aefd3c1c761d9bb49b60132b8e07597004d416c72385c52017501fcf864a0e7fe90295"
        "57e1ce7fddbb24918dce7272789345c2b2e9fa0a76d0dde6171437026f7ad9b0cbd067b447ca6ddaad3075e3ba25b3348272b596ba108f1957306508"
        "9d9c080f3117711d55e0379a89",
        65537
    },
};

enum {
    LIMBS_MAX = 128,                /* 4,096-bit moduli at most */
    SIGNATURE_BYTES_MAX = 8192,     /* a signature packet, decoded from its armor */
    HASHED_SUBPACKETS_MAX = 4096
};

typedef struct {
    uint32_t limb[LIMBS_MAX];       /* little-endian */
} Number;

/* ---- the arithmetic ---- */

static void number_from_bytes(Number *x, const uint8_t *bytes, size_t length) {
    memset(x, 0, sizeof *x);
    for (size_t i = 0; i < length; ++i) {
        size_t position = length - 1 - i;           /* bytes[position] is the i-th byte from the low end */
        x->limb[i / 4] |= (uint32_t)bytes[position] << (8 * (i % 4));
    }
}

static void number_to_bytes(const Number *x, uint8_t *bytes, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        size_t position = length - 1 - i;
        bytes[position] = (uint8_t)(x->limb[i / 4] >> (8 * (i % 4)));
    }
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* The modulus of `key` as bytes (big-endian); its length in bytes, 0 when the text is not hexadecimal or too long. */
static size_t modulus_bytes(const RsaKey *key, uint8_t *out, size_t out_size) {
    size_t digits = strlen(key->modulus);
    size_t length = (digits + 1) / 2;
    if (length > out_size) {
        return 0;
    }
    memset(out, 0, length);
    for (size_t i = 0; i < digits; ++i) {
        int value = hex_digit(key->modulus[digits - 1 - i]);
        if (value < 0) {
            return 0;
        }
        size_t byte = length - 1 - i / 2;
        if (i % 2 == 0) {
            out[byte] |= (uint8_t)value;
        } else {
            out[byte] |= (uint8_t)(value << 4);
        }
    }
    return length;
}

/* -1, 0, 1 as a is below, equal to or above b, over `limbs` limbs. */
static int compare_limbs(const uint32_t *a, const uint32_t *b, size_t limbs) {
    for (size_t i = limbs; i > 0; --i) {
        if (a[i - 1] != b[i - 1]) {
            if (a[i - 1] < b[i - 1]) {
                return -1;
            }
            return 1;
        }
    }
    return 0;
}

static void subtract_limbs(uint32_t *a, const uint32_t *b, size_t limbs) {
    uint64_t borrow = 0;
    for (size_t i = 0; i < limbs; ++i) {
        uint64_t difference = (uint64_t)a[i] - b[i] - borrow;
        a[i] = (uint32_t)difference;
        borrow = (difference >> 32) & 1;
    }
}

/* out = a * b mod m, with `limbs` limbs in each (a and b below m). By schoolbook multiplication into twice the limbs, then the
 * remainder bit by bit from the top (shift in a bit, subtract m when the remainder is not below it). */
static void multiply_mod(Number *out, const Number *a, const Number *b, const Number *m, size_t limbs) {
    uint32_t product[2 * LIMBS_MAX];
    memset(product, 0, sizeof product);
    for (size_t i = 0; i < limbs; ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; j < limbs; ++j) {
            uint64_t t = (uint64_t)a->limb[i] * b->limb[j] + product[i + j] + carry;
            product[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        product[i + limbs] = (uint32_t)carry;
    }
    uint32_t remainder[LIMBS_MAX + 1];
    uint32_t modulus[LIMBS_MAX + 1];
    memset(remainder, 0, sizeof remainder);
    memcpy(modulus, m->limb, limbs * sizeof modulus[0]);
    modulus[limbs] = 0;
    for (size_t bit = 2 * limbs * 32; bit > 0; --bit) {
        size_t index = bit - 1;
        uint32_t incoming = (product[index / 32] >> (index % 32)) & 1;
        for (size_t k = limbs + 1; k > 0; --k) {               /* remainder = 2 * remainder + incoming */
            uint32_t below = 0;
            if (k - 1 > 0) {
                below = remainder[k - 2] >> 31;
            }
            remainder[k - 1] = (remainder[k - 1] << 1) | below;
        }
        remainder[0] |= incoming;
        if (compare_limbs(remainder, modulus, limbs + 1) >= 0) {
            subtract_limbs(remainder, modulus, limbs + 1);
        }
    }
    memset(out, 0, sizeof *out);
    memcpy(out->limb, remainder, limbs * sizeof out->limb[0]);
}

/* out = base ^ exponent mod m, left to right. */
static void power_mod(Number *out, const Number *base, uint32_t exponent, const Number *m, size_t limbs) {
    Number result;
    memset(&result, 0, sizeof result);
    result.limb[0] = 1;
    for (int bit = 31; bit >= 0; --bit) {
        Number squared;
        multiply_mod(&squared, &result, &result, m, limbs);
        result = squared;
        if ((exponent >> bit) & 1) {
            Number product;
            multiply_mod(&product, &result, base, m, limbs);
            result = product;
        }
    }
    *out = result;
}

/* ---- the armor and the packet ---- */

static int base64_value(uint8_t c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

/* The bytes inside "-----BEGIN PGP SIGNATURE-----": after the headers (up to the first empty line), up to the checksum line ("=")
 * or the END line. Returns the number of bytes decoded, 0 with `why` when the armor is not one. */
static size_t dearmor(const uint8_t *text, size_t length, uint8_t *out, size_t out_size, char *why, size_t why_size) {
    static const char begin[] = "-----BEGIN PGP SIGNATURE-----";
    size_t at = 0;
    if (length < sizeof begin - 1 || memcmp(text, begin, sizeof begin - 1) != 0) {
        snprintf(why, why_size, "the signature does not begin with \"%s\"", begin);
        return 0;
    }
    /* skip the BEGIN line and the header lines, up to an empty line */
    bool found_blank = false;
    while (at < length) {
        size_t line_start = at;
        while (at < length && text[at] != '\n') {
            at += 1;
        }
        size_t line_end = at;
        if (at < length) {
            at += 1;
        }
        if (line_end > line_start && text[line_end - 1] == '\r') {
            line_end -= 1;
        }
        if (line_end == line_start) {
            found_blank = true;
            break;
        }
    }
    if (!found_blank) {
        snprintf(why, why_size, "the signature's armor has no empty line after its headers");
        return 0;
    }
    uint32_t accumulator = 0;
    int bits = 0;
    size_t used = 0;
    while (at < length) {
        uint8_t c = text[at];
        if (c == '=' || c == '-') {
            break;                                  /* the checksum line (or the END line), or the padding */
        }
        at += 1;
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            continue;
        }
        int value = base64_value(c);
        if (value < 0) {
            snprintf(why, why_size, "the signature's armor has a character that is not base64 (0x%02x)", c);
            return 0;
        }
        accumulator = (accumulator << 6) | (uint32_t)value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (used == out_size) {
                snprintf(why, why_size, "the signature is longer than %zu bytes", out_size);
                return 0;
            }
            out[used] = (uint8_t)(accumulator >> bits);
            used += 1;
        }
    }
    if (used == 0) {
        snprintf(why, why_size, "the signature's armor holds nothing");
    }
    return used;
}

typedef struct {
    int type;                       /* 0x00 binary document, 0x01 canonical text document */
    int hash;                       /* 10: SHA-512 */
    const uint8_t *hashed;          /* version through the hashed subpackets: what the hash covers after the data */
    size_t hashed_length;
    uint8_t issuer[8];              /* the key id of the signer: which built-in key to check with, nothing more */
    bool has_issuer;
    bool has_created;
    uint32_t created;               /* the creation time, seconds since the epoch */
    uint32_t lifetime;              /* seconds after the creation time that the signature expires; 0: never */
    uint8_t left16[2];              /* the first two bytes of the hash */
    const uint8_t *value;           /* the RSA signature, big-endian */
    size_t value_length;
} Signature;

static uint32_t read_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Reads `length` bytes of subpackets (RFC 4880 5.2.3.1). The hashed ones are covered by the signature: of them the creation time (2),
 * the expiry (3) and the issuer (16, a key id, or 33, a v4 fingerprint whose last 8 bytes are the key id) are kept, and a critical
 * one of any other kind makes the signature invalid. The unhashed ones are not covered, and anyone can change them: only an issuer is
 * read from them, when the hashed ones name none, since it does no more than choose the key the signature is checked with. False
 * with `why` when the subpackets are malformed or a critical one is not understood. */
static bool read_subpackets(const uint8_t *p, size_t length, bool hashed, Signature *sig, char *why, size_t why_size) {
    const char *area = "unhashed";
    if (hashed) {
        area = "hashed";
    }
    size_t at = 0;
    while (at < length) {
        size_t size = p[at];
        at += 1;
        if (size >= 192 && size < 255) {
            if (at >= length) {
                snprintf(why, why_size, "the signature's %s subpackets are malformed", area);
                return false;
            }
            size = ((size - 192) << 8) + p[at] + 192;
            at += 1;
        } else if (size == 255) {
            if (length - at < 4) {
                snprintf(why, why_size, "the signature's %s subpackets are malformed", area);
                return false;
            }
            size = read_u32(p + at);
            at += 4;
        }
        if (size == 0 || size > length - at) {
            snprintf(why, why_size, "the signature's %s subpackets are malformed", area);
            return false;
        }
        int type = p[at] & 0x7f;
        bool critical = (p[at] & 0x80) != 0;
        const uint8_t *body = p + at + 1;
        size_t body_length = size - 1;
        at += size;
        bool key_id = type == 16 && body_length == 8;
        bool fingerprint = type == 33 && body_length == 21 && body[0] == 4;
        if (key_id || fingerprint) {
            if (!hashed && sig->has_issuer) {
                continue;                   /* (the hashed issuer stays) */
            }
            if (key_id) {
                memcpy(sig->issuer, body, 8);
            } else {
                memcpy(sig->issuer, body + 1 + 12, 8);
            }
            sig->has_issuer = true;
            continue;
        }
        if (!hashed) {
            continue;                       /* nothing else of the unhashed subpackets is read */
        }
        if (type == 2 || type == 3) {
            if (body_length != 4) {
                snprintf(why, why_size, "the signature's hashed subpacket of type %d is not 4 bytes long", type);
                return false;
            }
            if (type == 2) {
                sig->created = read_u32(body);
                sig->has_created = true;
            } else {
                sig->lifetime = read_u32(body);
            }
            continue;
        }
        if (critical) {
            snprintf(why, why_size, "the signature has a critical subpacket that NuTeX does not understand (type %d)", type);
            return false;
        }
    }
    return true;
}

static bool parse_signature(const uint8_t *p, size_t length, Signature *sig, char *why, size_t why_size) {
    memset(sig, 0, sizeof *sig);
    if (length < 2) {
        snprintf(why, why_size, "the signature is empty");
        return false;
    }
    uint8_t tag_byte = p[0];
    size_t at = 1;
    size_t body_length = 0;
    int tag = 0;
    if ((tag_byte & 0x80) == 0) {
        snprintf(why, why_size, "the signature does not begin with a packet");
        return false;
    }
    if (tag_byte & 0x40) {                          /* new format */
        tag = tag_byte & 0x3f;
        uint8_t first = p[at];
        at += 1;
        if (first < 192) {
            body_length = first;
        } else if (first < 224) {
            if (at >= length) {
                snprintf(why, why_size, "the signature packet is cut short");
                return false;
            }
            body_length = ((size_t)(first - 192) << 8) + p[at] + 192;
            at += 1;
        } else if (first == 255) {
            if (length - at < 4) {
                snprintf(why, why_size, "the signature packet is cut short");
                return false;
            }
            body_length = ((size_t)p[at] << 24) | ((size_t)p[at + 1] << 16) | ((size_t)p[at + 2] << 8) | p[at + 3];
            at += 4;
        } else {
            snprintf(why, why_size, "the signature packet has a partial length");
            return false;
        }
    } else {                                        /* old format */
        tag = (tag_byte >> 2) & 0x0f;
        int kind = tag_byte & 3;
        size_t size = 0;
        if (kind == 0) {
            size = 1;
        } else if (kind == 1) {
            size = 2;
        } else if (kind == 2) {
            size = 4;
        } else {
            snprintf(why, why_size, "the signature packet has an indeterminate length");
            return false;
        }
        if (length - at < size) {
            snprintf(why, why_size, "the signature packet is cut short");
            return false;
        }
        for (size_t i = 0; i < size; ++i) {
            body_length = (body_length << 8) | p[at + i];
        }
        at += size;
    }
    if (tag != 2) {
        snprintf(why, why_size, "the first packet is not a signature (tag %d)", tag);
        return false;
    }
    if (body_length > length - at) {
        snprintf(why, why_size, "the signature packet is cut short");
        return false;
    }
    const uint8_t *body = p + at;
    if (body_length < 10 || body[0] != 4) {
        snprintf(why, why_size, "the signature is not a version 4 signature");
        return false;
    }
    sig->type = body[1];
    int public_key_algorithm = body[2];
    sig->hash = body[3];
    if (sig->type != 0x00 && sig->type != 0x01) {
        snprintf(why, why_size, "the signature is not of a document (type 0x%02x)", sig->type);
        return false;
    }
    if (public_key_algorithm != 1) {
        snprintf(why, why_size, "the signature is not an RSA signature (algorithm %d)", public_key_algorithm);
        return false;
    }
    if (sig->hash != 10) {
        snprintf(why, why_size, "the signature does not use SHA-512 (hash algorithm %d)", sig->hash);
        return false;
    }
    size_t hashed_subpackets = ((size_t)body[4] << 8) | body[5];
    if (hashed_subpackets > HASHED_SUBPACKETS_MAX || 6 + hashed_subpackets + 2 > body_length) {
        snprintf(why, why_size, "the signature's hashed subpackets do not fit in it");
        return false;
    }
    sig->hashed = body;
    sig->hashed_length = 6 + hashed_subpackets;
    if (!read_subpackets(body + 6, hashed_subpackets, true, sig, why, why_size)) {
        return false;
    }
    if (!sig->has_created) {
        snprintf(why, why_size, "the signature has no creation time among its hashed subpackets");
        return false;
    }
    size_t cursor = 6 + hashed_subpackets;
    size_t unhashed_subpackets = ((size_t)body[cursor] << 8) | body[cursor + 1];
    cursor += 2;
    if (unhashed_subpackets > body_length - cursor || body_length - cursor - unhashed_subpackets < 2 + 2) {
        snprintf(why, why_size, "the signature's unhashed subpackets do not fit in it");
        return false;
    }
    if (!read_subpackets(body + cursor, unhashed_subpackets, false, sig, why, why_size)) {
        return false;
    }
    cursor += unhashed_subpackets;
    sig->left16[0] = body[cursor];
    sig->left16[1] = body[cursor + 1];
    cursor += 2;
    size_t bits = ((size_t)body[cursor] << 8) | body[cursor + 1];
    cursor += 2;
    size_t bytes = (bits + 7) / 8;
    if (bytes == 0 || bytes > body_length - cursor) {
        snprintf(why, why_size, "the signature's RSA value does not fit in it");
        return false;
    }
    if (bytes != body_length - cursor) {
        snprintf(why, why_size, "the signature packet has bytes after its RSA value");
        return false;
    }
    if (at + body_length != length) {
        snprintf(why, why_size, "the signature has bytes after its packet");
        return false;
    }
    sig->value = body + cursor;
    sig->value_length = bytes;
    if (!sig->has_issuer) {
        snprintf(why, why_size, "the signature does not name the key that made it");
        return false;
    }
    return true;
}

/* The key id (the last 8 bytes of the fingerprint) of `key` matches `issuer`. */
static bool key_matches(const RsaKey *key, const uint8_t issuer[8]) {
    size_t digits = strlen(key->fingerprint);
    if (digits != 40) {
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        int high = hex_digit(key->fingerprint[24 + 2 * i]);
        int low = hex_digit(key->fingerprint[24 + 2 * i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        if ((uint8_t)((high << 4) | low) != issuer[i]) {
            return false;
        }
    }
    return true;
}

/* The digest a signature covers: the data (with its line ends made CR LF for a text signature), the hashed part of the packet,
 * and the trailer (0x04 0xff and the hashed part's length, 32 bits). */
static void signed_digest(const Signature *sig, const uint8_t *data, size_t length, uint8_t digest[SHA512_DIGEST_BYTES]) {
    Sha512 h;
    sha512_init(&h);
    if (sig->type == 0x01) {
        size_t run = 0;                             /* start of the bytes not yet hashed */
        for (size_t i = 0; i < length; ++i) {
            if (data[i] == '\n' && (i == 0 || data[i - 1] != '\r')) {
                sha512_update(&h, data + run, i - run);
                sha512_update(&h, "\r\n", 2);
                run = i + 1;
            }
        }
        sha512_update(&h, data + run, length - run);
    } else {
        sha512_update(&h, data, length);
    }
    sha512_update(&h, sig->hashed, sig->hashed_length);
    uint8_t trailer[6];
    trailer[0] = 0x04;
    trailer[1] = 0xff;
    trailer[2] = (uint8_t)(sig->hashed_length >> 24);
    trailer[3] = (uint8_t)(sig->hashed_length >> 16);
    trailer[4] = (uint8_t)(sig->hashed_length >> 8);
    trailer[5] = (uint8_t)sig->hashed_length;
    sha512_update(&h, trailer, sizeof trailer);
    sha512_final(&h, digest);
}

static bool verify_with_keys(const RsaKey *keys, size_t nkeys, int64_t now, const uint8_t *data, size_t length,
                             const uint8_t *signature, size_t signature_length, char *why, size_t why_size) {
    uint8_t packet[SIGNATURE_BYTES_MAX];
    size_t packet_length = dearmor(signature, signature_length, packet, sizeof packet, why, why_size);
    if (packet_length == 0) {
        return false;
    }
    Signature sig;
    if (!parse_signature(packet, packet_length, &sig, why, why_size)) {
        return false;
    }
    const RsaKey *key = NULL;
    for (size_t i = 0; i < nkeys; ++i) {
        if (key_matches(&keys[i], sig.issuer)) {
            key = &keys[i];
        }
    }
    if (key == NULL) {
        snprintf(why, why_size, "the signature was made by key %02X%02X%02X%02X%02X%02X%02X%02X, which is not TeX Live's", sig.issuer[0],
                 sig.issuer[1], sig.issuer[2], sig.issuer[3], sig.issuer[4], sig.issuer[5], sig.issuer[6], sig.issuer[7]);
        return false;
    }
    uint8_t digest[SHA512_DIGEST_BYTES];
    signed_digest(&sig, data, length, digest);
    if (digest[0] != sig.left16[0] || digest[1] != sig.left16[1]) {
        snprintf(why, why_size, "the signature is not of these bytes (its digest begins otherwise)");
        return false;
    }
    uint8_t modulus[LIMBS_MAX * 4];
    size_t k = modulus_bytes(key, modulus, sizeof modulus);
    if (k == 0 || k % 4 != 0) {
        snprintf(why, why_size, "the built-in key %s is malformed", key->fingerprint);
        return false;
    }
    if (sig.value_length > k) {
        snprintf(why, why_size, "the signature's RSA value is longer than the key");
        return false;
    }
    size_t limbs = k / 4;
    Number n;
    Number s;
    Number m;
    number_from_bytes(&n, modulus, k);
    number_from_bytes(&s, sig.value, sig.value_length);
    if (compare_limbs(s.limb, n.limb, limbs) >= 0) {
        snprintf(why, why_size, "the signature's RSA value is not below the key's modulus");
        return false;
    }
    power_mod(&m, &s, key->exponent, &n, limbs);
    uint8_t encoded[LIMBS_MAX * 4];
    number_to_bytes(&m, encoded, k);
    /* EMSA-PKCS1-v1_5 (RFC 8017, 9.2): 00 01 FF..FF 00, the DigestInfo of SHA-512, the digest */
    static const uint8_t digest_info[19] = {
        0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40
    };
    size_t tail = sizeof digest_info + SHA512_DIGEST_BYTES;
    if (k < tail + 11) {
        snprintf(why, why_size, "the key is too short for a SHA-512 signature");
        return false;
    }
    uint8_t expected[LIMBS_MAX * 4];
    expected[0] = 0x00;
    expected[1] = 0x01;
    memset(expected + 2, 0xff, k - tail - 3);
    expected[k - tail - 1] = 0x00;
    memcpy(expected + k - tail, digest_info, sizeof digest_info);
    memcpy(expected + k - SHA512_DIGEST_BYTES, digest, SHA512_DIGEST_BYTES);
    if (memcmp(encoded, expected, k) != 0) {
        snprintf(why, why_size, "the signature does not verify with TeX Live's key %s", key->fingerprint);
        return false;
    }
    if (sig.lifetime != 0 && now >= (int64_t)sig.created + (int64_t)sig.lifetime) {
        snprintf(why, why_size, "the signature expired %lld seconds after it was made", (long long)sig.lifetime);
        return false;
    }
    return true;
}

bool openpgp_verify_texlive(const uint8_t *data, size_t length, const uint8_t *signature, size_t signature_length, char *why,
                            size_t why_size) {
    size_t nkeys = sizeof TEXLIVE_KEYS / sizeof TEXLIVE_KEYS[0];
    return verify_with_keys(TEXLIVE_KEYS, nkeys, (int64_t)time(NULL), data, length, signature, signature_length, why, why_size);
}
