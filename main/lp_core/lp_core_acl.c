#include "lp_core_acl.h"
#include "lp_core_fram.h"
#include "lp_crypto.h"
#include "../meshcore_crypto_shared.h"
#include <string.h>

/* External from main module */
extern meshcore_shared_t meshcore_shared;

/* MRU Cache in LP SRAM */
static lp_acl_cache_entry_t s_acl_cache[MC_ACL_CACHE_SIZE];
static uint8_t s_cache_head = 0;

/* Pending Management Buffers */
static lp_pending_ecdh_t s_pending_ecdh[MC_ACL_PENDING_ECDH_SIZE];
static uint8_t s_pending_ecdh_head = 0;

static lp_pending_ack_t s_pending_ack[MC_ACL_PENDING_ACK_SIZE];

/* External forward declaration for the ACK handler in meshcore.c */
extern void lp_handle_txt_msg_ack(uint8_t *raw, uint8_t raw_len);

void lp_acl_init(bool force)
{
    if (meshcore_shared.lp_acl_initialized && !force) {
        return; /* Already initialized in shared RAM */
    }

    memset((void*)meshcore_shared.lp_acl_index, 0xFF, sizeof(meshcore_shared.lp_acl_index));
    lp_acl_clear_cache();
    
    /* Scan FRAM to build the index */
    for (uint16_t i = 0; i < MC_ACL_MAX_CONTACTS; i++) {
        lp_acl_update_slot(i);
    }
    
    meshcore_shared.lp_acl_initialized = 1;
}

void lp_acl_update_slot(uint16_t slot)
{
    if (slot >= MC_ACL_MAX_CONTACTS) return;

    uint32_t addr = MC_ACL_FRAM_BASE + (slot * MC_ACL_RECORD_SIZE);
    uint8_t first_byte;
    uint8_t flags;
    
    if (fram_read(addr, &first_byte, 1) != 0) return;
    if (fram_read(addr + 64, &flags, 1) != 0) return;

    if (flags & 0x80) { /* is_active bit */
        /* If index for this prefix is empty, point it to this slot.
         * Collisions are handled by scanning forward from this slot. */
        if (meshcore_shared.lp_acl_index[first_byte] == 0xFFFF) {
            meshcore_shared.lp_acl_index[first_byte] = slot;
        }
    } else {
        /* If this slot was the index head, we need to find the next valid slot
         * with the same prefix to update the index. */
        if (meshcore_shared.lp_acl_index[first_byte] == slot) {
            meshcore_shared.lp_acl_index[first_byte] = 0xFFFF;
            /* Simple scan forward to find the next candidate */
            for (uint16_t j = 1; j < 16; j++) {
                uint16_t next_slot = (slot + j) % MC_ACL_MAX_CONTACTS;
                uint32_t next_addr = MC_ACL_FRAM_BASE + (next_slot * MC_ACL_RECORD_SIZE);
                uint8_t next_fb, next_fl;
                if (fram_read(next_addr, &next_fb, 1) == 0 && (next_fb == first_byte)) {
                    if (fram_read(next_addr + 64, &next_fl, 1) == 0 && (next_fl & 0x80)) {
                        meshcore_shared.lp_acl_index[first_byte] = next_slot;
                        break;
                    }
                }
            }
        }
    }
    
    /* Invalidate cache since record changed */
    lp_acl_clear_cache();
}

/* ---- Pending Management Implementation ---- */

void lp_acl_add_pending_ecdh(uint8_t src_hash, const uint8_t *pub_key32)
{
    /* Check if already in list to avoid duplicates */
    if (lp_acl_is_pending_ecdh(src_hash)) return;

    /* Add to local circular buffer (LP-internal, used by lp_acl_trigger_pending_acks) */
    s_pending_ecdh[s_pending_ecdh_head].src_hash = src_hash;
    if (pub_key32) {
        memcpy(s_pending_ecdh[s_pending_ecdh_head].pub_key, pub_key32, 32);
    } else {
        memset(s_pending_ecdh[s_pending_ecdh_head].pub_key, 0, 32);
    }
    s_pending_ecdh[s_pending_ecdh_head].timestamp =
        (uint32_t)meshcore_shared.lp_timestamp;
    s_pending_ecdh_head = (s_pending_ecdh_head + 1) % MC_ACL_PENDING_ECDH_SIZE;

    /* Mirror to shared memory so HP-core sees the new pending contact
     * immediately on wakeup (WAKEUP_REASON_NEW_CONTACT path). */
    uint8_t cnt = meshcore_shared.pending_ecdh_count;
    if (cnt < MC_ACL_PENDING_ECDH_SIZE && pub_key32) {
        memcpy((void *)meshcore_shared.pending_ecdh[cnt].pub_key, pub_key32, 32);
        meshcore_shared.pending_ecdh_count = cnt + 1;
    }
}

bool lp_acl_is_pending_ecdh(uint8_t src_hash)
{
    for (int i = 0; i < MC_ACL_PENDING_ECDH_SIZE; i++) {
        if (s_pending_ecdh[i].src_hash == src_hash) return true;
    }
    return false;
}

bool lp_acl_exists(uint8_t src_hash_prefix)
{
    return meshcore_shared.lp_acl_index[src_hash_prefix] != 0xFFFF;
}

bool lp_acl_add_pending_ack(const uint8_t *packet, uint8_t len, uint8_t src_hash)
{
    if (len > 64) len = 64; /* Safety cap for header storage */

    for (int i = 0; i < MC_ACL_PENDING_ACK_SIZE; i++) {
        if (!s_pending_ack[i].is_valid) {
            memcpy(s_pending_ack[i].packet, packet, len);
            s_pending_ack[i].len = len;
            s_pending_ack[i].src_hash = src_hash;
            s_pending_ack[i].is_valid = true;
            return true;
        }
    }
    return false; /* Buffer full */
}

void lp_acl_trigger_pending_acks(uint8_t src_hash)
{
    for (int i = 0; i < MC_ACL_PENDING_ACK_SIZE; i++) {
        if (s_pending_ack[i].is_valid && s_pending_ack[i].src_hash == src_hash) {
            /* Now that we have the secret, try to generate the ACK */
            lp_handle_txt_msg_ack(s_pending_ack[i].packet, s_pending_ack[i].len);
            
            /* Clear pending entry */
            s_pending_ack[i].is_valid = false;
        }
    }
    
    /* Remove from Pending ECDH list as it's now a known contact */
    for (int j = 0; j < MC_ACL_PENDING_ECDH_SIZE; j++) {
        if (s_pending_ecdh[j].src_hash == src_hash) {
            s_pending_ecdh[j].src_hash = 0;
        }
    }
}

void lp_acl_clear_cache(void)
{
    memset(s_acl_cache, 0, sizeof(s_acl_cache));
    s_cache_head = 0;
}

static void update_cache(const uint8_t *pub_key, const uint8_t *secret)
{
    /* Simple circular buffer for MRU cache */
    memcpy(s_acl_cache[s_cache_head].public_key, pub_key, 32);
    memcpy(s_acl_cache[s_cache_head].shared_secret, secret, 32);
    s_cache_head = (s_cache_head + 1) % MC_ACL_CACHE_SIZE;
}

bool lp_acl_get_secret(uint8_t pub_key_prefix, const uint8_t *full_pub_key, uint8_t *out_pub_key, uint8_t *out_secret)
{
    /* 1. Check SRAM Cache first */
    for (int i = 0; i < MC_ACL_CACHE_SIZE; i++) {
        bool match = false;
        if (full_pub_key) {
            match = (memcmp(s_acl_cache[i].public_key, full_pub_key, 32) == 0);
        } else {
            match = (s_acl_cache[i].public_key[0] == pub_key_prefix);
        }

        if (match && s_acl_cache[i].public_key[0] != 0) { /* Avoid matching empty cache */
            if (out_pub_key) memcpy(out_pub_key, s_acl_cache[i].public_key, 32);
            memcpy(out_secret, s_acl_cache[i].shared_secret, 32);
            return true;
        }
    }

    /* 2. Check Index and FRAM */
    uint16_t slot = meshcore_shared.lp_acl_index[pub_key_prefix];
    if (slot == 0xFFFF) {
        return false;
    }

    /* Scan up to 16 subsequent slots to resolve potential collisions */
    for (uint16_t i = 0; i < 16; i++) {
        uint16_t current_slot = (slot + i) % MC_ACL_MAX_CONTACTS;
        uint32_t addr = MC_ACL_FRAM_BASE + (current_slot * MC_ACL_RECORD_SIZE);
        
        uint8_t record_pub[32];
        uint8_t flags;
        
        if (fram_read(addr, record_pub, 32) != 0) return false;
        if (fram_read(addr + 64, &flags, 1) != 0) return false;

        if (!(flags & 0x80)) continue; /* Skip inactive */
        if (pub_key_prefix != record_pub[0]) continue;

        bool match = false;
        if (full_pub_key) {
            match = (memcmp(record_pub, full_pub_key, 32) == 0);
        } else {
            match = true;
        }

        if (match) {
            uint8_t enc_secret[32];
            if (fram_read(addr + 32, enc_secret, 32) != 0) return false;
            lp_aes128_ecb_decrypt(MC_MASTER_KEY, out_secret, enc_secret, 32);
            if (out_pub_key) memcpy(out_pub_key, record_pub, 32);
            update_cache(record_pub, out_secret);
            return true;
        }
    }

    return false;
}
