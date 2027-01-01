#include "mc_crypto_esp.h"

#include <string.h>
#include <stdlib.h>

#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"
#include "mbedtls/private/aes.h"
#include "ed_25519.h"

static void esp_sha256_cb(const uint8_t *data, size_t len, uint8_t out32[32])
{
    mbedtls_sha256(data, (uint32_t)len, out32, 0);
}

static void hmac_rfc2104(const uint8_t *key, uint16_t key_len, const uint8_t *data, size_t data_len, uint8_t out32[32])
{
    uint8_t k_ipad[64], k_opad[64], inner_hash[32], actual_key[32];

    if (key_len > 64) {
        mbedtls_sha256(key, key_len, actual_key, 0);
        key = actual_key;
        key_len = 32;
    }

    memset(k_ipad, 0x36, sizeof(k_ipad));
    memset(k_opad, 0x5c, sizeof(k_opad));
    for (int i = 0; i < key_len; i++) {
        k_ipad[i] ^= key[i];
        k_opad[i] ^= key[i];
    }

    uint8_t stack_buf[64 + 256];
    uint8_t *work = stack_buf;
    if (data_len > 256) {
        work = (uint8_t *)malloc(64 + data_len);
        if (!work) {
            memset(out32, 0, 32);
            return;
        }
    }

    memcpy(work, k_ipad, 64);
    if (data_len) memcpy(work + 64, data, data_len);
    mbedtls_sha256(work, (uint32_t)(64 + data_len), inner_hash, 0);

    memcpy(work, k_opad, 64);
    memcpy(work + 64, inner_hash, 32);
    mbedtls_sha256(work, 96, out32, 0);

    if (work != stack_buf) free(work);
    memset(k_ipad, 0, sizeof(k_ipad));
    memset(k_opad, 0, sizeof(k_opad));
    memset(inner_hash, 0, sizeof(inner_hash));
    memset(actual_key, 0, sizeof(actual_key));
}

static void esp_hmac_cb(const uint8_t *key, uint16_t key_len, const uint8_t *data, size_t data_len, uint8_t out32[32])
{
    hmac_rfc2104(key, key_len, data, data_len, out32);
}

static int esp_aes_block(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16], int mode)
{
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int r1 = (mode == MBEDTLS_AES_ENCRYPT) ? mbedtls_aes_setkey_enc(&aes, key16, 128)
                                           : mbedtls_aes_setkey_dec(&aes, key16, 128);
    int r2 = (r1 == 0) ? mbedtls_aes_crypt_ecb(&aes, mode, in16, out16) : r1;
    mbedtls_aes_free(&aes);
    return (r2 == 0) ? 0 : -1;
}

static int esp_aes_enc_cb(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
    return esp_aes_block(key16, in16, out16, MBEDTLS_AES_ENCRYPT);
}

static int esp_aes_dec_cb(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
    return esp_aes_block(key16, in16, out16, MBEDTLS_AES_DECRYPT);
}

static void esp_ecdh_cb(uint8_t out32[32], const uint8_t pub32[32], const uint8_t prv64[64])
{
    ed25519_key_exchange(out32, pub32, prv64);
}

static void esp_sign_cb(uint8_t sig64[64], const uint8_t *msg, size_t msg_len, const uint8_t pub32[32], const uint8_t prv64[64])
{
    ed25519_sign(sig64, msg, msg_len, pub32, prv64);
}

const mc_crypto_ops_t *mc_crypto_esp_ops(void)
{
    static const mc_crypto_ops_t s_ops = {
        .sha256 = esp_sha256_cb,
        .hmac_sha256 = esp_hmac_cb,
        .aes_enc_block = esp_aes_enc_cb,
        .aes_dec_block = esp_aes_dec_cb,
        .ecdh = esp_ecdh_cb,
        .sign_ed25519 = esp_sign_cb,
    };
    return &s_ops;
}
