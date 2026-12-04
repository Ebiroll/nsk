/*
 * The pieces of cryptography sshd needs that TweetNaCl does not have:
 * SHA-256 (FIPS 180-4), ChaCha20 in the original form with a 64-bit nonce
 * (as chacha20-poly1305@openssh.com uses it), and random numbers.
 */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include "neutrino.h"
#include "ssh.h"

/* ---- SHA-256 ----------------------------------------------------------------- */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha256_block(struct sha256 *c, const uint8_t *p)
{
    uint32_t w[64], a[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 |
               p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(a, c->h, sizeof(a));
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25);
        uint32_t ch = (a[4] & a[5]) ^ (~a[4] & a[6]);
        uint32_t t1 = a[7] + s1 + ch + K256[i] + w[i];
        uint32_t s0 = ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22);
        uint32_t maj = (a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]);
        uint32_t t2 = s0 + maj;
        a[7] = a[6]; a[6] = a[5]; a[5] = a[4]; a[4] = a[3] + t1;
        a[3] = a[2]; a[2] = a[1]; a[1] = a[0]; a[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++)
        c->h[i] += a[i];
}

void sha256_init(struct sha256 *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, iv, sizeof(iv));
    c->len = 0;
}

void sha256_update(struct sha256 *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n) {
        size_t have = c->len % 64, take = 64 - have < n ? 64 - have : n;
        memcpy(c->buf + have, p, take);
        c->len += take;
        p += take;
        n -= take;
        if (c->len % 64 == 0)
            sha256_block(c, c->buf);
    }
}

void sha256_final(struct sha256 *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad[72] = { 0x80 }, lenb[8];
    size_t padlen = (c->len % 64 < 56 ? 56 : 120) - c->len % 64;
    for (int i = 0; i < 8; i++)
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, pad, padlen);
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

/* ---- ChaCha20 ---------------------------------------------------------------- */

#define ROL(x, n) ((x) << (n) | (x) >> (32 - (n)))
#define QR(a, b, c, d) \
    a += b; d ^= a; d = ROL(d, 16); c += d; b ^= c; b = ROL(b, 12); \
    a += b; d ^= a; d = ROL(d, 8);  c += d; b ^= c; b = ROL(b, 7)

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* XOR `n` bytes with the key stream of (key, nonce), starting at block
 * `counter`. data may be NULL-free in place; out == in is fine. */
void chacha20_xor(const uint8_t key[32], const uint8_t nonce[8], uint64_t counter,
                  uint8_t *data, size_t n)
{
    uint32_t st[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };
    for (int i = 0; i < 8; i++)
        st[4 + i] = le32(key + 4 * i);
    st[14] = le32(nonce);
    st[15] = le32(nonce + 4);
    while (n) {
        uint32_t x[16];
        uint8_t block[64];
        st[12] = (uint32_t)counter;
        st[13] = (uint32_t)(counter >> 32);
        memcpy(x, st, sizeof(x));
        for (int i = 0; i < 10; i++) {
            QR(x[0], x[4], x[8], x[12]);  QR(x[1], x[5], x[9], x[13]);
            QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
            QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
            QR(x[2], x[7], x[8], x[13]);  QR(x[3], x[4], x[9], x[14]);
        }
        for (int i = 0; i < 16; i++) {
            uint32_t v = x[i] + st[i];
            block[4 * i] = (uint8_t)v;
            block[4 * i + 1] = (uint8_t)(v >> 8);
            block[4 * i + 2] = (uint8_t)(v >> 16);
            block[4 * i + 3] = (uint8_t)(v >> 24);
        }
        size_t take = n < 64 ? n : 64;
        for (size_t i = 0; i < take; i++)
            data[i] ^= block[i];
        data += take;
        n -= take;
        counter++;
    }
}

/* ---- random numbers ------------------------------------------------------------
 * From /dev/random where there is one (the Pi 4's hardware generator, served
 * by the board server). Everything is then stirred through ChaCha20 with a
 * pool that also takes the clock, so a short read does no harm. Without
 * /dev/random the clock is all there is: good enough to try things out
 * under QEMU, not for keys that matter. ssh_random_is_weak() tells. */

static uint8_t pool[32];
static uint64_t pool_count;
static int weak = -1;

void randombytes(unsigned char *out, unsigned long long n);

int ssh_random_is_weak(void)
{
    unsigned char probe;
    if (weak < 0)                               /* nothing has been asked for yet */
        randombytes(&probe, 1);
    return weak != 0;
}

void randombytes(unsigned char *out, unsigned long long n)
{
    struct sha256 c;
    uint8_t fresh[64], nonce[8];
    uint64_t t = ClockTime();
    long got = 0;

    /* The hardware is asked for the first numbers and now and then after
     * that; in between the pool carries what it gave. */
    memset(fresh, 0, sizeof(fresh));
    if (pool_count % 64 == 0) {
        int fd = open("/dev/random", O_RDONLY);
        if (fd >= 0) {
            got = read(fd, fresh, sizeof(fresh));
            close(fd);
        }
        if (weak != 0)
            weak = got < 32;
    }
    sha256_init(&c);                            /* new pool = H(old pool, hardware, time, count) */
    sha256_update(&c, pool, sizeof(pool));
    sha256_update(&c, fresh, sizeof(fresh));
    sha256_update(&c, &t, sizeof(t));
    sha256_update(&c, &pool_count, sizeof(pool_count));
    sha256_final(&c, pool);
    pool_count++;
    memcpy(nonce, &pool_count, 8);
    memset(out, 0, (size_t)n);
    chacha20_xor(pool, nonce, 1, out, (size_t)n);
    chacha20_xor(pool, nonce, 0, pool, sizeof(pool));   /* the output does not reveal the pool */
}
