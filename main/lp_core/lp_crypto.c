/*
 * lp_crypto.c
 *
 * Compact SHA256 + AES-128-ECB + HMAC-SHA256 for ESP32-P4 LP-core.
 *
 * Design goals:
 *   - Minimal code size (~2 KB total)
 *   - No dynamic memory, no OS, no libc beyond memcpy/memset
 *   - Correct and compatible with mbedtls output
 *
 * SHA256: Standard FIPS 180-4 implementation.
 * AES-128: Compact byte-oriented with pre-computed inverse S-box.
 * HMAC: RFC 2104 with SHA256.
 */

#include "lp_crypto.h"
#include <string.h>

/* ================================================================
 *  SHA-256
 * ================================================================ */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define CH(x, y, z)  (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define EP0(x) (ROR32(x, 2) ^ ROR32(x, 13) ^ ROR32(x, 22))
#define EP1(x) (ROR32(x, 6) ^ ROR32(x, 11) ^ ROR32(x, 25))
#define SIG0(x) (ROR32(x, 7) ^ ROR32(x, 18) ^ ((x) >> 3))
#define SIG1(x) (ROR32(x, 17) ^ ROR32(x, 19) ^ ((x) >> 10))

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | p[3];
}

static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[16];
    uint32_t a, b, c, d, e, f, g, h;

    for (int i = 0; i < 16; i++) {
        w[i] = be32(&block[i * 4]);
    }

    a = state[0]; b = state[1]; c = state[2]; d = state[3];
    e = state[4]; f = state[5]; g = state[6]; h = state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t wi = w[i & 15];
        if (i >= 16) {
            wi = SIG1(w[(i - 2) & 15]) + w[(i - 7) & 15] + SIG0(w[(i - 15) & 15]) + wi;
            w[i & 15] = wi;
        }
        uint32_t t1 = h + EP1(e) + CH(e, f, g) + K256[i] + wi;
        uint32_t t2 = EP0(a) + MAJ(a, b, c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void lp_sha256_init(lp_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6a09e667;
    ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372;
    ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f;
    ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab;
    ctx->state[7] = 0x5be0cd19;
    ctx->count = 0;
    ctx->buf_len = 0;
}

void lp_sha256_update(lp_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    while (len > 0) {
        size_t space = 64 - ctx->buf_len;
        size_t take = (len < space) ? len : space;
        memcpy(&ctx->buf[ctx->buf_len], data, take);
        ctx->buf_len += (uint8_t)take;
        ctx->count += take;
        data += take;
        len -= take;

        if (ctx->buf_len == 64) {
            sha256_transform(ctx->state, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

void lp_sha256_final(lp_sha256_ctx_t *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->count * 8;

    /* Pad: 0x80, then zeros, then 8-byte big-endian bit count */
    uint8_t pad = 0x80;
    lp_sha256_update(ctx, &pad, 1);

    pad = 0x00;
    while (ctx->buf_len != 56)
        lp_sha256_update(ctx, &pad, 1);

    uint8_t len_be[8];
    for (int i = 7; i >= 0; i--) {
        len_be[i] = (uint8_t)(bits & 0xFF);
        bits >>= 8;
    }
    lp_sha256_update(ctx, len_be, 8);

    for (int i = 0; i < 8; i++)
        be32_put(&out[i * 4], ctx->state[i]);
}

void lp_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    lp_sha256_ctx_t ctx;
    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, data, len);
    lp_sha256_final(&ctx, out);
}

/* ================================================================
 *  HMAC-SHA256 (RFC 2104)
 *  Key is always 32 bytes (== block size check not needed for ≤64).
 * ================================================================ */

void lp_hmac_sha256(const uint8_t key[32], const uint8_t *msg, size_t msg_len,
                                               uint8_t out[32])
{
    uint8_t pad[64];
    lp_sha256_ctx_t ctx;

    /* Inner hash: SHA256(k_ipad || msg); промежуточный digest пишем сразу в out (место вызывающего). */
    memset(pad, 0x36, sizeof(pad));
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];

    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, pad, 64);
    lp_sha256_update(&ctx, msg, msg_len);
    lp_sha256_final(&ctx, out);

    /* Outer hash: SHA256(k_opad || inner) — переиспользуем pad под k_opad после обновления ctx */
    memset(pad, 0x5c, sizeof(pad));
    for (int i = 0; i < 32; i++) pad[i] ^= key[i];

    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, pad, 64);
    lp_sha256_update(&ctx, out, 32);
    lp_sha256_final(&ctx, out);
}

/* ================================================================
 *  AES-128-ECB (decrypt only)
 *  Compact byte-oriented implementation with inverse S-box.
 * ================================================================ */

/* AES forward S-box (needed for key expansion) */
static const uint8_t sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

/* AES inverse S-box (for decryption) */
static const uint8_t inv_sbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

/* Round constants for key expansion */
static const uint8_t rcon[10] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

/* Expand 128-bit key into 44 round key words for decryption */
void lp_aes128_set_decrypt_key(lp_aes128_ctx_t *ctx, const uint8_t key[16])
{
    uint32_t *rk = ctx->rk;

    /* Copy key as first 4 words (big-endian-ish as uint32) */
    for (int i = 0; i < 4; i++) {
        rk[i] = ((uint32_t)key[4*i] << 24) | ((uint32_t)key[4*i+1] << 16) |
                ((uint32_t)key[4*i+2] << 8)  | key[4*i+3];
    }

    /* Key expansion */
    for (int i = 4; i < 44; i++) {
        uint32_t t = rk[i - 1];
        if (i % 4 == 0) {
            /* RotWord + SubWord + Rcon */
            t = ((uint32_t)sbox[(t >> 16) & 0xFF] << 24) |
                ((uint32_t)sbox[(t >>  8) & 0xFF] << 16) |
                ((uint32_t)sbox[(t)       & 0xFF] <<  8) |
                ((uint32_t)sbox[(t >> 24) & 0xFF]);
            t ^= ((uint32_t)rcon[i/4 - 1] << 24);
        }
        rk[i] = rk[i - 4] ^ t;
    }
}

/* xtime: multiply by x in GF(2^8) with irreducible polynomial 0x11b */
static inline uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1b));
}

/* Multiply in GF(2^8) */
static inline uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

void lp_aes128_decrypt_block(const lp_aes128_ctx_t *ctx,
                             const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    const uint32_t *rk = ctx->rk;

    /* Copy input and add last round key */
    for (int i = 0; i < 4; i++) {
        uint32_t k = rk[40 + i];
        s[4*i]   = in[4*i]   ^ (uint8_t)(k >> 24);
        s[4*i+1] = in[4*i+1] ^ (uint8_t)(k >> 16);
        s[4*i+2] = in[4*i+2] ^ (uint8_t)(k >> 8);
        s[4*i+3] = in[4*i+3] ^ (uint8_t)(k);
    }

    /* Rounds 9 down to 1 */
    for (int round = 9; round >= 1; round--) {
        /* Inverse ShiftRows */
        uint8_t t;
        t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;

        /* Inverse SubBytes */
        for (int i = 0; i < 16; i++)
            s[i] = inv_sbox[s[i]];

        /* AddRoundKey */
        for (int i = 0; i < 4; i++) {
            uint32_t k = rk[round * 4 + i];
            s[4*i]   ^= (uint8_t)(k >> 24);
            s[4*i+1] ^= (uint8_t)(k >> 16);
            s[4*i+2] ^= (uint8_t)(k >> 8);
            s[4*i+3] ^= (uint8_t)(k);
        }

        /* Inverse MixColumns */
        for (int c = 0; c < 4; c++) {
            uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
            s[4*c]   = gmul(a0,0x0e) ^ gmul(a1,0x0b) ^ gmul(a2,0x0d) ^ gmul(a3,0x09);
            s[4*c+1] = gmul(a0,0x09) ^ gmul(a1,0x0e) ^ gmul(a2,0x0b) ^ gmul(a3,0x0d);
            s[4*c+2] = gmul(a0,0x0d) ^ gmul(a1,0x09) ^ gmul(a2,0x0e) ^ gmul(a3,0x0b);
            s[4*c+3] = gmul(a0,0x0b) ^ gmul(a1,0x0d) ^ gmul(a2,0x09) ^ gmul(a3,0x0e);
        }
    }

    /* Round 0: InvShiftRows + InvSubBytes + AddRoundKey (no InvMixColumns) */
    {
        uint8_t t;
        t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
    }
    for (int i = 0; i < 16; i++)
        s[i] = inv_sbox[s[i]];
    for (int i = 0; i < 4; i++) {
        uint32_t k = rk[i];
        out[4*i]   = s[4*i]   ^ (uint8_t)(k >> 24);
        out[4*i+1] = s[4*i+1] ^ (uint8_t)(k >> 16);
        out[4*i+2] = s[4*i+2] ^ (uint8_t)(k >> 8);
        out[4*i+3] = s[4*i+3] ^ (uint8_t)(k);
    }
}

int lp_aes128_ecb_decrypt(const uint8_t key[16],
                          uint8_t *dest, const uint8_t *src, int src_len)
{
    if (src_len <= 0 || (src_len % 16) != 0)
        return 0;

    lp_aes128_ctx_t ctx;
    lp_aes128_set_decrypt_key(&ctx, key);

    int done = 0;
    while (done < src_len) {
        lp_aes128_decrypt_block(&ctx, src + done, dest + done);
        done += 16;
    }
    return done;
}
