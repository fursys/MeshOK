#pragma once

#include "mc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OpenSSL EVP/HMAC/SHA + components/ed25519 адаптер для host-тестов протокола. */
const mc_crypto_ops_t *mc_host_crypto_ops(void);

#ifdef __cplusplus
}
#endif
