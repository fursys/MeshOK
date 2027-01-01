/*
 * lp_crypto.h
 *
 * Compact SHA256, AES-128-ECB, and HMAC-SHA256 for LP-core.
 * No dynamic memory, no OS dependencies.
 * Used by LP-core to verify HMAC, decrypt TXT_MSG, and compute ACK CRC.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

/* ---- SHA-256 ---- */

typedef struct {
    uint32_t state[8];
    uint64_t count;          /* total bytes hashed */
    uint8_t  buf[64];        /* partial block buffer */
    uint8_t  buf_len;
} lp_sha256_ctx_t;

void lp_sha256_init(lp_sha256_ctx_t *ctx);
void lp_sha256_update(lp_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void lp_sha256_final(lp_sha256_ctx_t *ctx, uint8_t out[32]);

/* One-shot convenience */
void lp_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

/* ---- HMAC-SHA256 ---- */

/*
 * HMAC-SHA256 with 32-byte key.
 * out: 32 bytes of HMAC.
 */
void lp_hmac_sha256(const uint8_t key[32], const uint8_t *msg, size_t msg_len,
                    uint8_t out[32]);

/* ---- AES-128-ECB ---- */

typedef struct {
    uint32_t rk[44];        /* round keys (11 × 4 words) */
} lp_aes128_ctx_t;

void lp_aes128_set_decrypt_key(lp_aes128_ctx_t *ctx, const uint8_t key[16]);
void lp_aes128_decrypt_block(const lp_aes128_ctx_t *ctx,
                             const uint8_t in[16], uint8_t out[16]);

/*
 * AES-128-ECB decrypt multiple blocks.
 * src_len must be a multiple of 16.
 * Returns number of decrypted bytes.
 */
int lp_aes128_ecb_decrypt(const uint8_t key[16],
                          uint8_t *dest, const uint8_t *src, int src_len);
