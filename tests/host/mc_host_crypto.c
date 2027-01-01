#include "mc_host_crypto.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include "ed_25519.h"

static void hc_sha256(const uint8_t *data, size_t len, uint8_t out32[32])
{
    SHA256(data, len, out32);
}

static void hc_hmac(const uint8_t *key, uint16_t key_len, const uint8_t *data, size_t data_len, uint8_t out32[32])
{
    unsigned int ol = 0;
    HMAC(EVP_sha256(), key, (int)key_len, data, data_len, out32, &ol);
}

static int hc_aes_block(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16], int enc)
{
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -1;
    int ol = 0, fl = 0;
    int ok = (EVP_CipherInit_ex(ctx, EVP_aes_128_ecb(), NULL, key16, NULL, enc) == 1);
    if (ok) ok = (EVP_CIPHER_CTX_set_padding(ctx, 0) == 1);
    if (ok) ok = (EVP_CipherUpdate(ctx, out16, &ol, in16, 16) == 1);
    if (ok) ok = (EVP_CipherFinal_ex(ctx, out16 + ol, &fl) == 1);
    EVP_CIPHER_CTX_free(ctx);
    return ok ? 0 : -1;
}

static int hc_aes_enc(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]) { return hc_aes_block(key16, in16, out16, 1); }
static int hc_aes_dec(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]) { return hc_aes_block(key16, in16, out16, 0); }

static void hc_ecdh(uint8_t out32[32], const uint8_t pub32[32], const uint8_t prv64[64])
{
    ed25519_key_exchange(out32, pub32, prv64);
}

static void hc_sign(uint8_t sig64[64], const uint8_t *msg, size_t msg_len, const uint8_t pub32[32], const uint8_t prv64[64])
{
    ed25519_sign(sig64, msg, msg_len, pub32, prv64);
}

const mc_crypto_ops_t *mc_host_crypto_ops(void)
{
    static const mc_crypto_ops_t ops = {
        .sha256 = hc_sha256,
        .hmac_sha256 = hc_hmac,
        .aes_enc_block = hc_aes_enc,
        .aes_dec_block = hc_aes_dec,
        .ecdh = hc_ecdh,
        .sign_ed25519 = hc_sign,
    };
    return &ops;
}
