/* SHA-512 (FIPS 180-4, section 6.4). */
#include "sha512.h"

#include <string.h>

static const uint64_t K[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull,
    0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull, 0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull, 0x983e5152ee66dfabull,
    0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull,
    0x53380d139d95b3dfull, 0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull, 0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull,
    0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull,
    0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull, 0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull
};

static uint64_t rotate_right(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64 - n));
}

static void compress(Sha512 *h, const uint8_t block[128]) {
    uint64_t w[80];
    for (int t = 0; t < 16; ++t) {
        uint64_t word = 0;
        for (int b = 0; b < 8; ++b) {
            word = (word << 8) | block[8 * t + b];
        }
        w[t] = word;
    }
    for (int t = 16; t < 80; ++t) {
        uint64_t s0 = rotate_right(w[t - 15], 1) ^ rotate_right(w[t - 15], 8) ^ (w[t - 15] >> 7);
        uint64_t s1 = rotate_right(w[t - 2], 19) ^ rotate_right(w[t - 2], 61) ^ (w[t - 2] >> 6);
        w[t] = w[t - 16] + s0 + w[t - 7] + s1;
    }
    uint64_t a = h->state[0];
    uint64_t b = h->state[1];
    uint64_t c = h->state[2];
    uint64_t d = h->state[3];
    uint64_t e = h->state[4];
    uint64_t f = h->state[5];
    uint64_t g = h->state[6];
    uint64_t k = h->state[7];
    for (int t = 0; t < 80; ++t) {
        uint64_t sum1 = rotate_right(e, 14) ^ rotate_right(e, 18) ^ rotate_right(e, 41);
        uint64_t choose = (e & f) ^ (~e & g);
        uint64_t t1 = k + sum1 + choose + K[t] + w[t];
        uint64_t sum0 = rotate_right(a, 28) ^ rotate_right(a, 34) ^ rotate_right(a, 39);
        uint64_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = sum0 + majority;
        k = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h->state[0] += a;
    h->state[1] += b;
    h->state[2] += c;
    h->state[3] += d;
    h->state[4] += e;
    h->state[5] += f;
    h->state[6] += g;
    h->state[7] += k;
}

void sha512_init(Sha512 *h) {
    static const uint64_t initial[8] = {
        0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
        0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull
    };
    memcpy(h->state, initial, sizeof initial);
    h->length_low = 0;
    h->length_high = 0;
    h->used = 0;
}

void sha512_update(Sha512 *h, const void *data, size_t length) {
    const uint8_t *bytes = data;
    uint64_t before = h->length_low;
    h->length_low += (uint64_t)length;
    if (h->length_low < before) {
        h->length_high += 1;
    }
    while (length > 0) {
        size_t room = sizeof h->block - h->used;
        size_t take = length;
        if (take > room) {
            take = room;
        }
        memcpy(h->block + h->used, bytes, take);
        h->used += take;
        bytes += take;
        length -= take;
        if (h->used == sizeof h->block) {
            compress(h, h->block);
            h->used = 0;
        }
    }
}

void sha512_final(Sha512 *h, uint8_t digest[SHA512_DIGEST_BYTES]) {
    /* the length in bits, 128 bits big-endian, taken before the padding is hashed */
    uint64_t bits_low = h->length_low << 3;
    uint64_t bits_high = (h->length_high << 3) | (h->length_low >> 61);
    uint8_t pad[256];
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80;
    size_t pad_length = 128 + 112 - h->used;
    if (h->used < 112) {
        pad_length = 112 - h->used;
    }
    for (int b = 0; b < 8; ++b) {
        pad[pad_length + b] = (uint8_t)(bits_high >> (56 - 8 * b));
        pad[pad_length + 8 + b] = (uint8_t)(bits_low >> (56 - 8 * b));
    }
    uint64_t saved_low = h->length_low;
    uint64_t saved_high = h->length_high;
    sha512_update(h, pad, pad_length + 16);
    h->length_low = saved_low;
    h->length_high = saved_high;
    for (int i = 0; i < 8; ++i) {
        for (int b = 0; b < 8; ++b) {
            digest[8 * i + b] = (uint8_t)(h->state[i] >> (56 - 8 * b));
        }
    }
}

void sha512_digest_hex(const uint8_t digest[SHA512_DIGEST_BYTES], char hex[SHA512_HEX_BYTES]) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < SHA512_DIGEST_BYTES; ++i) {
        hex[2 * i] = digits[digest[i] >> 4];
        hex[2 * i + 1] = digits[digest[i] & 15];
    }
    hex[2 * SHA512_DIGEST_BYTES] = 0;
}

void sha512_hex(const void *data, size_t length, char hex[SHA512_HEX_BYTES]) {
    Sha512 h;
    sha512_init(&h);
    sha512_update(&h, data, length);
    uint8_t digest[SHA512_DIGEST_BYTES];
    sha512_final(&h, digest);
    sha512_digest_hex(digest, hex);
}
