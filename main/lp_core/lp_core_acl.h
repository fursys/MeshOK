#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "../meshcore_shared.h"

/**
 * ACL Record structure (logical view in FRAM)
 * [00-31]: Public Key (32 bytes)
 * [32-63]: Encrypted Shared Secret (32 bytes)
 * [64]   : Flags (Bit 7: is_active)
 *
 * Note: Byte 63 was previously used for flags, but this corrupted the
 * last byte of enc_secret (AES-128-ECB second block). Now flags are
 * stored in a separate byte 64, keeping enc_secret intact.
 * MC_ACL_RECORD_SIZE = 65.
 */

typedef struct {
    uint8_t public_key[32];
    uint8_t shared_secret[32]; /* Decrypted, only in RAM cache */
} lp_acl_cache_entry_t;

/**
 * @brief Initialize the ACL system (build index from FRAM)
 * @param force If true, rebuild index even if already initialized in shared memory
 */
void lp_acl_init(bool force);

/**
 * @brief Update index for a specific FRAM slot (called after HP write/delete)
 * @param slot The slot index (0..MC_ACL_MAX_CONTACTS-1)
 */
void lp_acl_update_slot(uint16_t slot);

/* ---- Pending Management (ADVERT pipeline) ---- */

/* MC_ACL_PENDING_ECDH_SIZE is defined in meshcore_shared.h (shared with HP) */
#define MC_ACL_PENDING_ACK_SIZE   2

typedef struct {
    uint8_t  src_hash;     /* First byte of sender's public key (prefix) */
    uint8_t  pub_key[32];  /* Full Ed25519 public key (for HP ECDH) */
    uint32_t timestamp;    /* When ADVERT was received (optional) */
} lp_pending_ecdh_t;

typedef struct {
    uint8_t  packet[64];   /* Copy of the message packet (enough for ACK) */
    uint8_t  len;
    uint8_t  src_hash;
    bool     is_valid;
} lp_pending_ack_t;

/**
 * @brief Register a potential new contact from an ADVERT packet.
 * @param src_hash    First byte of the public key (prefix / index key)
 * @param pub_key32   Full 32-byte Ed25519 public key (for HP ECDH + shared mem mirror)
 */
void lp_acl_add_pending_ecdh(uint8_t src_hash, const uint8_t *pub_key32);

/**
 * @brief Check if a sender is in the pending ECDH list
 */
bool lp_acl_is_pending_ecdh(uint8_t src_hash);

/**
 * @brief Check if a contact prefix is in the ACL index
 */
bool lp_acl_exists(uint8_t src_hash_prefix);

/**
 * @brief Store a packet that is waiting for an ACL secret to be computed
 */
bool lp_acl_add_pending_ack(const uint8_t *packet, uint8_t len, uint8_t src_hash);

/**
 * @brief Check for and send any pending ACKs for a newly added contact slot
 */
void lp_acl_trigger_pending_acks(uint8_t src_hash);

/**
 * @brief Find a contact's shared secret by its public key hash (first byte)
 * 
 * @param pub_key_prefix The first byte of the public key (hash)
 * @param full_pub_key   Full 32-byte public key (for collision resolution, optional)
 * @param out_pub_key    Buffer to store the matched 32-byte public key (optional)
 * @param out_secret     Buffer to store the 32-byte shared secret
 * @return true if found and decrypted, false otherwise
 */
bool lp_acl_get_secret(uint8_t pub_key_prefix, const uint8_t *full_pub_key, uint8_t *out_pub_key, uint8_t *out_secret);

/**
 * @brief Clear the ACL cache
 */
void lp_acl_clear_cache(void);
