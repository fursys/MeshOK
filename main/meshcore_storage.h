/*
 * meshcore_storage.h
 *
 * SD-card contact/channel/message storage for MeshCore.
 *
 * Based on meshcore-open protocol:
 *   - Contacts identified by 6-byte public key prefix
 *   - Channels identified by index (0..39) with name + PSK
 *   - Messages stored per-contact and per-channel on SD card
 *   - Identity (own name, own pub key prefix) stored in NVS
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
typedef int32_t esp_err_t;
#ifndef ESP_OK
#define ESP_OK 0
#endif
#ifndef ESP_FAIL
#define ESP_FAIL -1
#endif
#ifndef ESP_ERR_TIMEOUT
#define ESP_ERR_TIMEOUT 0x107
#endif
#ifndef ESP_ERR_NOT_FOUND
#define ESP_ERR_NOT_FOUND 0x105
#endif
#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif
#endif
#include "meshcore_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Constants ---- */
#define MC_STORE_MAX_CONTACTS     500
#define MC_STORE_MAX_CHANNELS       40
#define MC_STORE_MAX_NAME          32
#define MC_STORE_PUB_KEY_LEN       32   /* Ed25519 public key size */
#define MC_STORE_PRV_KEY_LEN       64   /* Ed25519 private key size */
#define MC_STORE_PUBKEY_PREFIX_LEN  6   /* bytes shown in UI / contact list */
#define MC_STORE_MAX_MSG_TEXT     161
#define MC_STORE_MAX_MSGS_PER_CHAT 50
#define MC_SCOPE_NAME_LEN           31   /* max 30 chars + NUL ("", "*", or "#name") */
#define MC_MAX_KNOWN_REGIONS        32

/* Contact flags */
#define MC_CONTACT_FLAG_FAVORITE  0x01

/* Message status */
#define MC_MSG_STATUS_OK        0
#define MC_MSG_STATUS_PENDING   1
#define MC_MSG_STATUS_SENT      2
#define MC_MSG_STATUS_DELIVERED  3
#define MC_MSG_STATUS_FAILED    4

/* ---- Data structures ---- */

typedef struct {
    uint8_t  pub_key_prefix[MC_STORE_PUBKEY_PREFIX_LEN];
    uint8_t  pub_key[MC_STORE_PUB_KEY_LEN];   /* Full Ed25519 pub key (for ECDH TX) */
    char     name[MC_STORE_MAX_NAME];
    uint8_t  type;               /* MC_CONTACT_* */
    uint8_t  flags;              /* MC_CONTACT_FLAG_* */
    int8_t   path_length;        /* -1=flood, 0=direct, N=hops */
    int8_t   last_snr;           /* SNR x4 */
    uint32_t last_seen;          /* seconds since boot */
    uint16_t total_msgs;
    uint16_t unread_count;
    uint32_t last_read_msg_index;  /* Index of last read message (0-based) */
    bool     has_location;
} mc_contact_t;

typedef struct {
    uint8_t  index;              /* channel slot 0..39 */
    char     name[MC_STORE_MAX_NAME];
    uint8_t  psk[32];            /* AES key, 16 or 32 bytes */
    uint8_t  psk_len;            /* actual PSK length (16 or 32) */
    uint8_t  hash;               /* SHA256(PSK)[0] — MeshCore channel_hash */
    uint16_t total_msgs;
    uint16_t unread_count;
    uint32_t last_read_msg_index;  /* Index of last read message (0-based) */
    char     scope[MC_SCOPE_NAME_LEN]; /* "" = use default, "*" = unscoped, "#name" = region scope */
    uint32_t retention_sec;            /* Message Retention: seconds to keep, 0 = All (keep forever) */
} mc_channel_t;

typedef struct __attribute__((packed)) {
    uint32_t timestamp;
    uint32_t msg_index;          /* Sequential message index (0-based) */
    uint8_t  is_outgoing;
    uint8_t  status;             /* MC_MSG_STATUS_* */
    int8_t   snr;
    uint8_t  sender_prefix[MC_STORE_PUBKEY_PREFIX_LEN];
    uint8_t  text_len;
    uint8_t  path_len_enc;
    uint8_t  path_bytes[MC_MAX_PATH_SIZE];
    /* followed by text_len bytes of UTF-8 text */
} mc_stored_msg_hdr_t;

typedef struct {
    uint32_t timestamp;
    uint32_t msg_index;          /* Sequential message index (0-based) */
    bool     is_outgoing;
    uint8_t  status;
    int8_t   snr;
    char     sender_name[MC_STORE_MAX_NAME];
    char     text[MC_STORE_MAX_MSG_TEXT];
    uint8_t  path_len_enc;
    uint8_t  path_bytes[MC_MAX_PATH_SIZE];
    /* Этап 4 (только RAM-структура, на диске не сериализуется): */
    uint64_t record_uid;         /* 0 в legacy v1, ненулевой в v2 */
    uint32_t seq;                /* 1-based монотонный seq (для v1 = msg_index + 1) */
    uint8_t  reason;             /* причина/флаг статуса (MC_STORE_REASON_*) */
} mc_message_t;

typedef struct {
    char    name[MC_STORE_MAX_NAME];
    /* Full Ed25519 keypair (generated once on first boot) */
    uint8_t pub_key[MC_STORE_PUB_KEY_LEN];   /* 32 bytes */
    uint8_t prv_key[MC_STORE_PRV_KEY_LEN];   /* 64 bytes */
    /* Derived convenience fields */
    uint8_t pub_key_prefix[MC_STORE_PUBKEY_PREFIX_LEN]; /* first 6 bytes of pub_key */
    uint8_t identity_hash;  /* first byte of pub_key (MeshCore PATH_HASH_SIZE=1) */
} mc_identity_t;

/* ---- API ---- */

int  meshcore_storage_init(void);

/**
 * @brief Lightweight identity loader for early-wakeup (NEW_CONTACT) path.
 *
 * Reads pub_key/prv_key from NVS into the internal s_identity so that
 * meshcore_storage_shared_secret() works. Does NOT touch SD card, does
 * NOT take s_storage_mutex, does NOT generate new keys if missing.
 *
 * @return true  if a valid keypair was loaded from NVS,
 *         false if NVS is empty or keys are missing (caller should
 *               fall through to full init which generates new keys).
 */
bool meshcore_storage_load_identity_only(void);

/* Identity */
const mc_identity_t *meshcore_storage_get_identity(void);
void meshcore_storage_set_name(const char *name);

/* Sign a message with the device private key (Ed25519, output sig=64 bytes) */
void meshcore_storage_sign(uint8_t *sig64, const uint8_t *message, size_t msg_len);

/* ECDH: compute shared secret with another node's public key (secret=32 bytes) */
void meshcore_storage_shared_secret(uint8_t *secret32, const uint8_t *other_pub_key32);

/**
 * @brief Encrypt a 32-byte ECDH secret with the device's MC_MASTER_KEY
 *        using AES-128-ECB (two blocks).  Output is 32 bytes.
 *
 * Used by the early-wakeup (NEW_CONTACT) handler to prepare the payload
 * for meshcore_manager_acl_write() without going through the full
 * sync_contact_to_acl() path (which requires s_contacts[]).
 */
void meshcore_storage_encrypt_master_secret(uint8_t *enc_secret32,
                                            const uint8_t *secret32);

/* Contacts */
int  meshcore_storage_get_contact_count(void);
const mc_contact_t *meshcore_storage_get_contact(int index);
int  meshcore_storage_find_contact(const uint8_t *prefix6);
int  meshcore_storage_add_contact(const uint8_t *pub_key32, const char *name,
                                   uint8_t type, int8_t path_length, int8_t snr);
bool meshcore_storage_contact_is_favorite(int index);
void meshcore_storage_set_contact_favorite(int index, bool favorite);
void meshcore_storage_remove_contact(int index);
void meshcore_storage_clear_contacts(void);

/**
 * @brief Sync all loaded contacts to the LP Core FRAM ACL.
 */
void meshcore_storage_sync_acl_all(void);

/* Auto-add mode for new contacts discovered from ADVERT packets */
uint8_t meshcore_storage_get_auto_add_mode(void);
void    meshcore_storage_set_auto_add_mode(uint8_t mode);

/* Path hash size (MeshCore v1.11+): 1, 2, or 3 bytes per hop identifier.
 * Controls how many bytes of the public key are used as dest/src hashes
 * in outgoing TX packets. Default = 1 (v1.0 compatible). */
uint8_t meshcore_storage_get_hash_size(void);
void    meshcore_storage_set_hash_size(uint8_t size);  /* size: 1, 2, or 3 */

/* Default flood scope (MeshCore TransportKey, 16 bytes) for outgoing scoped flood packets.
 * All-zero key = unscoped ("*"). Persisted in NVS and pushed to LP-core ACKs.
 * Applies to flood ADVERT, flood DM (TXT_MSG), flood ACKs and channels with scope == "". */
void    meshcore_storage_set_flood_scope_key(const uint8_t key[16]); /* NULL or all-zero clears */
void    meshcore_storage_set_flood_scope_name(const char *name);     /* region name ("rdu"/"#rdu"), NULL/""/"*" clears */
void    meshcore_storage_get_flood_scope_key(uint8_t out_key[16]);
const char *meshcore_storage_get_flood_scope_name(void);             /* "" when unscoped, else "#name" */
bool    meshcore_storage_flood_scope_active(void);

/* Per-channel Region Scope: "" = inherit default, "*" = force unscoped, else region name ("#name").
 * Returns true when effective scope is scoped and fills out_key[16]. */
void    meshcore_storage_set_channel_scope(uint8_t slot, const char *name);

/* Message Retention (per-channel auto-delete of old messages).
 * retention_sec: 0 = All (keep forever), else period in seconds.
 * Cleanup runs in background on core 1 ONLY while user session + screen are active
 * (never on headless LP-core buffer-drain wakeups). */
void    meshcore_storage_set_channel_retention(uint8_t slot, uint32_t retention_sec);
uint32_t meshcore_storage_get_channel_retention(uint8_t slot);
void    meshcore_storage_wait_retention_idle(uint32_t timeout_ms);
bool    meshcore_storage_resolve_channel_scope_key(const mc_channel_t *ch, uint8_t out_key[16]);

/* Region TransportKey = SHA256("#name")[0..15] (MeshCore auto hashtag region). */
bool    meshcore_scope_key_from_name(const char *name, uint8_t out_key[16]);

/* Known regions list for UI dropdowns (bare names without '#', e.g. "rdu"), persisted in NVS. */
int     meshcore_storage_get_region_count(void);
const char *meshcore_storage_get_region(int index);                  /* bare name or NULL */
bool    meshcore_storage_add_region(const char *name);
bool    meshcore_storage_remove_region(int index);

/* Channels */
int  meshcore_storage_get_channel_count(void);
const mc_channel_t *meshcore_storage_get_channel(int index);
/* psk_len: 16 = 128-bit key, 32 = 256-bit key.
 * channel_hash is computed internally as SHA256(PSK)[0]. */
void meshcore_storage_set_channel(uint8_t slot, const char *name,
                                   const uint8_t *psk, uint8_t psk_len);
void meshcore_storage_remove_channel(uint8_t slot);

/* Push channel hashes to LP-core filter (call after storage init and after any
 * channel add/remove). Requires meshcore_manager to be initialized. */
void meshcore_storage_sync_channel_hashes(void);

/* Messages */
int  meshcore_storage_load_contact_msgs(int contact_idx,
                                         mc_message_t *msgs, int max_msgs);
int  meshcore_storage_load_channel_msgs(uint8_t channel_slot,
                                         mc_message_t *msgs, int max_msgs);

/**
 * @brief Load messages with offset (for lazy loading / pagination).
 * @param contact_idx   Contact index (or -1 for channel).
 * @param channel_slot  Channel slot (used if contact_idx < 0).
 * @param msgs          Output array.
 * @param max_msgs      Maximum messages to load.
 * @param offset        Number of messages to skip from the beginning.
 *                      (offset=0 loads the first max_msgs, offset=100 skips first 100)
 * @return Number of messages loaded, or 0 if none.
 */
int  meshcore_storage_load_contact_msgs_with_offset(int contact_idx,
                                                     mc_message_t *msgs,
                                                     int max_msgs, int offset);
int  meshcore_storage_load_channel_msgs_with_offset(uint8_t channel_slot,
                                                     mc_message_t *msgs,
                                                     int max_msgs, int offset);

/**
 * @brief Get total number of messages for a contact/channel.
 */
int  meshcore_storage_get_contact_msg_count(int contact_idx);
int  meshcore_storage_get_channel_msg_count(uint8_t channel_slot);

/**
 * @brief Increment unread count for a contact/channel.
 * Call this when a new message arrives but the user hasn't seen it.
 */
void meshcore_storage_increment_contact_unread(int contact_idx);
void meshcore_storage_increment_channel_unread(uint8_t channel_slot);

/**
 * @brief Find the position (index) of the last unread message.
 * @param contact_idx   Contact index (or -1 for channel).
 * @param channel_slot  Channel slot (used if contact_idx < 0).
 * @param msgs          Array of loaded messages.
 * @param msg_count     Number of messages in the array.
 * @param base_offset   The offset of the first message in @p msgs
 *                      relative to the full message list.
 * @return Index in @p msgs (0-based) of the last unread message,
 *         or -1 if all messages are read or no unread messages exist.
 *
 * The function checks messages from newest to oldest and returns the
 * first unread message it finds (which is the last unread chronologically).
 */
int  meshcore_storage_find_last_unread_msg_position(int contact_idx,
                                                     uint8_t channel_slot,
                                                     const mc_message_t *msgs,
                                                     int msg_count,
                                                     int base_offset);
void meshcore_storage_note_tx_packet_seen(const uint8_t *raw, uint8_t raw_len);

esp_err_t meshcore_storage_append_outgoing_contact(const uint8_t *dest_prefix6,
                                                   const char *text, uint8_t status,
                                                   uint32_t timestamp);
/* Точная цель DM по полному 32-байтному публичному ключу (если известен); иначе fallback на prefix6. */
esp_err_t meshcore_storage_append_outgoing_contact_key(const uint8_t *pub_key32,
                                                       const uint8_t *dest_prefix6,
                                                       const char *text, uint8_t status,
                                                       uint32_t timestamp);
esp_err_t meshcore_storage_append_outgoing_channel(uint8_t channel_slot,
                                                   const char *text, uint8_t status,
                                                   uint32_t timestamp);

/* Безопасные копии элементов по позиции в массиве (для фоновых worker'ов вместо сырых указателей). */
bool meshcore_storage_copy_contact(int index, mc_contact_t *out);
bool meshcore_storage_copy_channel(int index, mc_channel_t *out);
bool meshcore_storage_is_inited(void);
void meshcore_storage_get_task_stack_hwm_words(uint32_t *store_words, uint32_t *acl_words);

/* Мост пула окон batch_window (4 слота в PSRAM) для транзакционного дренажа в meshcore_manager.c. */
bool meshcore_storage_batch_alloc(int *out_index, uint16_t *out_generation, uint32_t timeout_ms);
void meshcore_storage_batch_fill(int index, const uint8_t *data, uint16_t data_len,
                                 uint16_t msg_count, uint8_t source);
esp_err_t meshcore_storage_batch_submit_and_wait(int index, uint16_t generation,
                                                 uint16_t *out_commit_bytes,
                                                 uint16_t *out_commit_items,
                                                 uint16_t *out_store_err,
                                                 uint16_t *out_processed_items,
                                                 uint32_t timeout_ms);
void meshcore_storage_batch_free(int index, uint16_t generation);

/* Тестовые хуки (действуют только в сборке CONFIG_MESHOK_MC_TEST_FAULTS=y). */
void meshcore_storage_test_set_base_dir(const char *dir);
void meshcore_storage_test_fault_set(uint32_t fail_mask, uint32_t fail_on_call, uint32_t delay_ms, bool enospc);
void meshcore_storage_test_set_persistent_write_fault(bool enable);
uint32_t meshcore_storage_test_fault_get_injected(void);
void meshcore_storage_test_get_load_errors(bool *contacts_err, bool *channels_err);
void meshcore_storage_test_reload_from_disk(void);
void meshcore_storage_test_restart_set(int op_idx, uint32_t call_n);
void meshcore_storage_test_restart_clear(void);
uint32_t meshcore_storage_test_restart_calls_seen(int op_idx);
int meshcore_storage_test_clean_retention_slot(uint8_t slot, uint32_t cutoff_ts);
int meshcore_storage_test_write_v1_chat(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                       int count, uint32_t ts_base, uint32_t unread_v1);
void meshcore_storage_mark_contact_read(int contact_idx);
void meshcore_storage_mark_channel_read(uint8_t channel_slot);
void meshcore_storage_set_contact_read_upto(int contact_idx, uint32_t last_read_msg_index);
void meshcore_storage_set_channel_read_upto(uint8_t channel_slot, uint32_t last_read_msg_index);
int  meshcore_storage_total_unread(void);
void meshcore_storage_clear_contact_msgs(int contact_idx);
void meshcore_storage_clear_channel_msgs(uint8_t channel_slot);

/**
 * Process a raw incoming LoRa packet — auto-detects type,
 * creates/updates contact if needed, appends message.
 * Called from the drain task for every packet from LP ring-buffer.
 */

void meshcore_storage_save(void);
void meshcore_storage_save_now(void);  /* Force immediate save (e.g., on sleep) */

/* ---- Timestamp helper ---- */
/* Returns current UNIX timestamp from LP-core shared memory (DS3231-backed).
 * Falls back to esp_timer-based counter if LP-core/RTC is not available.
 * Used by UI to compute relative time strings ("X min ago"). */
uint32_t meshcore_storage_get_unix_timestamp(void);

/* ---- TX packet builders ---- */
/* Build a MeshCore ADVERT flood packet (announces our identity).
 * out must be at least 220 bytes. Returns total byte count or -1. */
int meshcore_tx_build_advert(uint8_t *out, int max_len);

/* Build a GRP_TXT flood packet to a channel.
 * out must be at least 220 bytes. Returns total byte count or -1. */
int meshcore_tx_build_group_text(uint8_t *out, int max_len,
                                  const mc_channel_t *ch, const char *text);

/* Build a TXT_MSG flood packet to a contact (requires full pub_key in contact).
 * out must be at least 220 bytes. Returns total byte count or -1. */
int meshcore_tx_build_contact_text(uint8_t *out, int max_len,
                                    const mc_contact_t *c, const char *text);

/**
 * Pre-compute ECDH shared secrets for all known contacts and write them
 * to the LP-core's shared memory table (lp_contacts[]).  Must be called
 * before HP-core goes to sleep so LP-core can decrypt incoming TXT_MSG
 * and send ACKs autonomously.
 *
 * shared: pointer to the LP-core shared memory structure.
 */
typedef void (*meshcore_new_msg_callback_t)(bool is_channel, int index, const mc_message_t *msg);

/**
 * @brief Set callback for new message notifications.
 * @param cb  Callback function (or NULL to disable).
 *
 * The callback is invoked when a new message is received and stored.
 * This allows the UI to update in real-time when a chat is open.
 */
void meshcore_storage_set_new_msg_callback(meshcore_new_msg_callback_t cb);

/**
 * @brief Callback type for ADVERT notifications.
 * @param contact_index  Index of the contact that was added/updated, or -1 if
 *                       the advert was filtered out and no contact was created.
 * @param is_new         true if a new contact was added, false if existing was updated.
 * @param user_data      Opaque pointer passed to meshcore_storage_set_advert_callback().
 */
typedef void (*meshcore_advert_callback_t)(int contact_index, bool is_new, void *user_data);

/**
 * @brief Set callback for ADVERT notifications.
 * @param cb        Callback function (or NULL to disable).
 * @param user_data Opaque pointer passed through to the callback.
 *
 * The callback is invoked when an ADVERT packet is processed and a contact
 * is added or updated.  This allows the UI to refresh the contacts list
 * so that last_seen timestamps are displayed correctly.
 */
void meshcore_storage_set_advert_callback(meshcore_advert_callback_t cb, void *user_data);

/* ---- Snapshot helpers и клиентский хук (этап 2 реструктуризации) ----
 * Snapshot-хелперы копируют значения под s_storage_mutex с ограниченным таймаутом и не возвращают
 * указатели на внутренние массивы. Клиентский хук вызывается на storage_task вне s_storage_mutex
 * параллельно с существующими UI callbacks (не перезаписывая их) и должен только быстро формировать
 * фиксированные POD-события (никаких LVGL вызовов и блокирующих операций). */

typedef enum {
    MC_STORE_EV_NEW_MSG_DM = 1,
    MC_STORE_EV_NEW_MSG_CH = 2,
    MC_STORE_EV_ADVERT = 3
} mc_store_ev_kind_t;

typedef struct {
    uint8_t kind;           /* mc_store_ev_kind_t */
    uint8_t is_new_contact; /* для ADVERT */
    uint8_t channel_slot;   /* для NEW_MSG_CH: устойчивый ch->index */
    uint8_t _pad;
    uint8_t pub_key[32];    /* NEW_MSG_DM / ADVERT: полный публичный ключ */
    mc_message_t msg;       /* NEW_MSG_* (текст используется локально, в событие клиента не копируется) */
} mc_store_event_info_t;

typedef void (*meshcore_storage_client_hook_t)(const mc_store_event_info_t *ev, void *user_data);

void meshcore_storage_set_client_event_hook(meshcore_storage_client_hook_t cb, void *user_data);

bool meshcore_storage_snapshot_identity(mc_identity_t *out);
int  meshcore_storage_snapshot_contacts(mc_contact_t *out, uint16_t max_count,
                                        uint16_t *out_total, uint32_t *out_gen, uint32_t timeout_ms);
uint32_t meshcore_storage_contacts_generation(void);
bool meshcore_storage_find_contact_by_key(const uint8_t pub_key32[32], mc_contact_t *out, int *out_index);
int  meshcore_storage_snapshot_channels(mc_channel_t *out, uint8_t max_count, uint8_t *out_count);
bool meshcore_storage_find_channel_by_slot(uint8_t slot, mc_channel_t *out, int *out_pos);
bool meshcore_storage_snapshot_settings_ram(uint8_t *hash_size, uint8_t *auto_add_mode,
                                            char *scope_name, size_t scope_size, bool *scope_active);
int  meshcore_storage_snapshot_regions(char out[][MC_SCOPE_NAME_LEN], uint8_t max_count, uint8_t *out_count);
int  meshcore_storage_find_region_index(const char *bare_or_hash_name);

bool meshcore_storage_set_contact_favorite_by_key(const uint8_t pub_key32[32], bool favorite);
bool meshcore_storage_remove_contact_by_key(const uint8_t pub_key32[32]);

/* Чтение страницы истории по offset_from_newest (0 = самые новые) в хронологическом порядке.
 * Запускается из вызывающего worker'а, файловое чтение выполняет storage_task.
 * Возвращает число прочитанных записей (>=0), -1 при ошибке/таймауте, -2 если чат не найден. */
int  meshcore_storage_query_chat_page(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                      mc_message_t *msgs, int max_msgs, uint32_t offset_from_newest,
                                      uint32_t *out_total_stored, uint32_t timeout_ms);

/* ---- Этап 4: расширенные store API (все исполняются на storage_task с bounded timeout) ---- */
/* expected_generation != 0 проверяется на store: возвращает -3 при CURSOR_STALE (out_generation свежий),
 * -2 если чат не найден, -1 при ошибке хранения/таймауте, >=0 число записей. */
int meshcore_storage_query_chat_page_ex(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                        mc_message_t *msgs, int max_msgs, uint32_t offset_from_newest,
                                        uint32_t expected_generation,
                                        uint32_t *out_total_stored, uint32_t *out_generation, uint32_t timeout_ms);
int meshcore_storage_load_msg_by_seq(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                     uint32_t seq, mc_message_t *out, uint32_t timeout_ms);
esp_err_t meshcore_storage_mark_chat_read_key(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                              bool all, uint32_t last_read_seq, uint32_t timeout_ms);
esp_err_t meshcore_storage_append_outgoing_contact_ex(const uint8_t *pub_key32, const uint8_t *dest_prefix6,
                                                      const char *text, uint8_t status, uint32_t timestamp,
                                                      uint32_t request_id, uint32_t *out_seq, uint64_t *out_uid);
esp_err_t meshcore_storage_append_outgoing_channel_ex(uint8_t channel_slot, const char *text, uint8_t status,
                                                      uint32_t timestamp, uint32_t request_id,
                                                      uint32_t *out_seq, uint64_t *out_uid);
/* last_read_seq для снимков view (DM по позиции s_contacts, каналы по slot): */
void meshcore_storage_read_seqs_snapshot(uint32_t *out_c_lrs_by_pos, uint32_t out_ch_lrs_by_slot[8]);
/* Точечное обновление статуса записи v2 по record_uid (UPDATE_STATUS); -1 если формат v1/не найдено. */
esp_err_t meshcore_storage_update_message_status(const uint8_t pub_key32[32], uint8_t channel_slot, bool is_dm,
                                                 uint64_t record_uid, uint32_t seq, uint8_t new_status);
void meshcore_storage_set_v2_migration_runtime(bool enable);
bool meshcore_storage_get_v2_migration_runtime(void);
esp_err_t meshcore_storage_flush_barrier(uint32_t timeout_ms);
/* Этап 6 R2: mount/unmount SD только через storage_task (MOUNT_SD/UNMOUNT_SD). */
bool meshcore_storage_on_store_task(void);
bool meshcore_storage_sd_is_mounted(void);
esp_err_t meshcore_storage_mount_sd(uint32_t timeout_ms);
esp_err_t meshcore_storage_unmount_sd(bool power_off_vo4, uint32_t timeout_ms);
void meshcore_storage_test_enable_v2_mode(bool enable);
int meshcore_storage_restore_all_from_v1bak(void);

/* ---- Этап 5: неблокирующие задания storage_task для mc_core_task (без ожидания SD вызывающим) ---- */
typedef struct {
    int16_t index;
    uint16_t gen;
    uint8_t is_batch;
    uint8_t active;
} mc_store_async_handle_t;

typedef struct {
    esp_err_t err;
    int result;
    uint32_t out_seq;
    uint64_t rec_uid;
    uint32_t out_total;
    uint32_t out_generation;
    uint16_t commit_bytes;
    uint16_t commit_items;
    uint16_t store_err;
    uint16_t msg_count;
} mc_async_store_result_t;

bool meshcore_storage_async_append_outgoing(mc_store_async_handle_t *out_h, bool is_dm,
                                            const uint8_t pub_key32[32], const uint8_t prefix6[6],
                                            uint8_t channel_slot, const char *text, uint8_t status,
                                            uint32_t timestamp, uint32_t request_id);
bool meshcore_storage_async_update_status(mc_store_async_handle_t *out_h, bool is_dm,
                                          const uint8_t pub_key32[32], uint8_t channel_slot,
                                          uint64_t record_uid, uint32_t seq, uint8_t new_status, uint8_t reason);
bool meshcore_storage_async_mark_read(mc_store_async_handle_t *out_h, bool is_dm,
                                      const uint8_t pub_key32[32], uint8_t channel_slot,
                                      bool all, uint32_t last_read_seq);
bool meshcore_storage_async_clear_chat(mc_store_async_handle_t *out_h, bool is_dm,
                                       const uint8_t pub_key32[32], uint8_t channel_slot);
bool meshcore_storage_async_remove_contact(mc_store_async_handle_t *out_h, const uint8_t pub_key32[32]);
bool meshcore_storage_async_remove_channel(mc_store_async_handle_t *out_h, uint8_t channel_slot);
bool meshcore_storage_async_clear_contacts(mc_store_async_handle_t *out_h);
bool meshcore_storage_async_save_channels(mc_store_async_handle_t *out_h);
bool meshcore_storage_async_save_identity(mc_store_async_handle_t *out_h);
bool meshcore_storage_async_clean_retention(mc_store_async_handle_t *out_h, uint8_t channel_slot, uint32_t cutoff_ts);

bool meshcore_storage_batch_submit_async(int index, uint16_t generation);
/* Возвращает 0 — ещё выполняется, 1 — готово (слот освобождён), -1 — слот уже не активен. */
int meshcore_storage_async_poll(mc_store_async_handle_t *h, mc_async_store_result_t *out_res);
void meshcore_storage_async_cancel(mc_store_async_handle_t *h);
void meshcore_storage_core_retention_set_busy(bool busy);
bool meshcore_storage_set_name_ram(const char *name);
bool meshcore_storage_set_channel_ram(uint8_t slot, const char *name, const uint8_t *psk, uint8_t psk_len);
bool meshcore_storage_set_channel_scope_ram(uint8_t slot, const char *name);
bool meshcore_storage_set_channel_retention_ram(uint8_t slot, uint32_t retention_sec);
bool meshcore_storage_async_load_by_seq(mc_store_async_handle_t *out_h, bool is_dm,
                                         const uint8_t pub_key32[32], uint8_t channel_slot,
                                         uint32_t seq, mc_message_t *out_msg_buf); /* откат v2→v1 из .v1bak на storage_task (с сохранением .v1bak) */

#ifdef __cplusplus
}
#endif
