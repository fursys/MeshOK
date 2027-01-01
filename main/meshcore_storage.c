/*
 * meshcore_storage.c — SD-card contact/channel/message storage for MeshCore.
 *
 * Этап 1: единый владелец файловых записей и RAM-счётчиков сообщений — storage_task.
 * Очередь передаёт только дескрипторы {slot_index, generation} в предвыделенные пулы в PSRAM.
 * Метаданные сохраняются атомарно (.tmp + .bak + rename), повреждённые файлы уходят в .corrupt.<n>
 * (никакого remove основного файла). ACL синхронизируется отдельной задачей mc_acl_task вне
 * s_storage_mutex и вне storage_task.
 */
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>
#include <stddef.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "meshcore_storage.h"
#include "meshcore_types.h"
#include "meshcore_shared.h"
#include "meshcore_manager.h"
#include "meshcore_crypto_shared.h"
#include "sleep_manager.h"
#include "esp_vfs_fat.h"
#include "mc_diag.h"
#include "mc_ingest.h"
#include "mc_vfs_ops.h"
#include "mc_vfs_posix.h"
#include "mc_store_filefmt.h"
#include "mc_store_fs.h"
#include "mc_store_service.h"
#include "meshcore/mc_lp_gateway.h"
#include "meshcore/mc_sd_power.h"
#include "esp_random.h"

extern uint32_t ulp_meshcore_shared;
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "ed_25519.h"
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"
#include "mbedtls/private/aes.h"
#include "mbedtls/md.h"

static const char *TAG = "mc_store";

#define BASE_DIR   "/sdcard/meshcore"
#define CHAT_DIR   BASE_DIR "/chat"
#define CHAN_DIR   BASE_DIR "/chan"
#define CONTACTS_FILE BASE_DIR "/contacts.bin"
#define CHANNELS_FILE BASE_DIR "/channels.bin"
#define NVS_NAMESPACE "meshcore"

#if CONFIG_MESHOK_MC_TEST_FAULTS
static const char *s_active_base_dir = BASE_DIR;
#define MC_TEST_DIR_BASE s_active_base_dir
static const char *contacts_meta_path(void)
{
    static char b[80];
    snprintf(b, sizeof(b), "%s/contacts.bin", s_active_base_dir);
    return b;
}
static const char *channels_meta_path(void)
{
    static char b[80];
    snprintf(b, sizeof(b), "%s/channels.bin", s_active_base_dir);
    return b;
}
#else
static inline const char *contacts_meta_path(void) { return CONTACTS_FILE; }
static inline const char *channels_meta_path(void) { return CHANNELS_FILE; }
#define MC_TEST_DIR_BASE BASE_DIR
#endif

#define MC_CIPHER_KEY_SIZE    16
#define MC_CIPHER_MAC_SIZE     2
#define MC_PUB_KEY_SIZE       32

#define MC_STORE_QUEUE_LEN    64
#define MC_STORE_POOL_SIZE    64
#define MC_BATCH_POOL_SIZE     4
#define MC_LOAD_STAGING_MAX    64
#define MC_BATCH_DESC_FLAG  0x8000u

#define MC_SLOT_FREE               0u
#define MC_SLOT_IN_USE             1u
#define MC_SLOT_DONE               2u
#define MC_SLOT_ABANDONED_WAIT_DONE 3u

typedef enum {
    MC_STORAGE_CMD_SAVE_CONTACTS = 0,
    MC_STORAGE_CMD_SAVE_CHANNELS,
    MC_STORAGE_CMD_SAVE_IDENTITY,
    MC_STORAGE_CMD_SAVE_DIRTY,
    MC_STORAGE_CMD_FLUSH_ALL,
    MC_STORAGE_CMD_APPEND_OUTGOING,
    MC_STORAGE_CMD_INGEST_ONE,
    MC_STORAGE_CMD_LOAD_MSGS,
    MC_STORAGE_CMD_DELETE_FILE,
    MC_STORAGE_CMD_CLEAR_CHAT,
    MC_STORAGE_CMD_ADD_CONTACT,
    MC_STORAGE_CMD_REMOVE_CONTACT,
    MC_STORAGE_CMD_CLEAR_CONTACTS,
    MC_STORAGE_CMD_CLEAN_RETENTION,
    MC_STORAGE_CMD_TEST_RELOAD,
    MC_STORAGE_CMD_LOAD_CHAT_PAGE,
    MC_STORAGE_CMD_REMOVE_CHANNEL,
    MC_STORAGE_CMD_MARK_READ,
    MC_STORAGE_CMD_LOAD_BY_SEQ,
    MC_STORAGE_CMD_UPDATE_MSG_STATUS,
    MC_STORAGE_CMD_RESTORE_V1BAK,
    MC_STORAGE_CMD_MOUNT_SD,
    MC_STORAGE_CMD_UNMOUNT_SD,
} mc_storage_cmd_t;

typedef struct {
    uint16_t slot_index;
    uint16_t generation;
} mc_storage_desc_t;

typedef struct {
    uint8_t state;
    uint8_t cmd;
    uint8_t has_full_pub_key;
    uint8_t is_dm;
    uint8_t contact_type;
    uint8_t status;
    uint8_t reason;
    uint8_t text_len;
    uint8_t raw_len;
    int8_t  snr;
    int8_t  path_length;
    int16_t contact_idx;
    int16_t channel_slot;
    int16_t max_msgs;
    int32_t offset;
    uint16_t generation;
    uint32_t total_stored;
    SemaphoreHandle_t done_sem;
    esp_err_t err;
    int result;
    uint32_t timestamp;
    uint32_t cutoff_ts;
    char name[MC_STORE_MAX_NAME];
    char path[64];
    uint8_t pub_key[32];
    uint8_t pub_key_prefix[MC_STORE_PUBKEY_PREFIX_LEN];
    mc_message_t *out_msgs;
    uint8_t data[MC_MAX_TRANS_UNIT];
    uint8_t mark_all;
    uint8_t fmt_is_v2;
    uint16_t req_u16;
    uint32_t lrs_arg;
    uint32_t expected_gen;
    uint32_t out_generation;
    int32_t store_code;
    uint32_t request_id;
    uint32_t out_seq;
    uint64_t rec_uid;
    mc_store_op_result_t op_res;
} mc_store_slot_t;

#define MC_BATCH_MAX_ITEMS  (MC_DUMP_BUFFER_SIZE / (MC_BUF_ENTRY_HDR_SIZE + 1) + 2)

typedef struct {
    uint8_t state;
    uint8_t source;
    uint16_t generation;
    uint16_t data_len;
    uint16_t msg_count;
    uint16_t commit_bytes;
    uint16_t commit_items;
    uint16_t store_err;
    SemaphoreHandle_t done_sem;
    uint16_t item_results[MC_BATCH_MAX_ITEMS];
    uint8_t data[MC_DUMP_BUFFER_SIZE];
} mc_batch_slot_t;

/* ---- In-RAM state ---- */
static mc_contact_t  *s_contacts = NULL;
static int           s_contact_count = 0;
static mc_channel_t  s_channels[MC_STORE_MAX_CHANNELS];
static int           s_channel_count = 0;
static SemaphoreHandle_t s_storage_mutex = NULL;
static StaticSemaphore_t s_storage_mutex_buf;
static SemaphoreHandle_t s_pool_mutex = NULL;
static StaticSemaphore_t s_pool_mutex_buf;

static QueueHandle_t s_storage_queue = NULL;
static TaskHandle_t  s_storage_task_handle = NULL;

static mc_store_slot_t *s_pool = NULL;
static mc_batch_slot_t *s_batch_pool = NULL;
static mc_message_t    *s_load_staging = NULL;
static mc_contact_t    *s_contact_snap = NULL;
static StaticSemaphore_t s_slot_sem_buf[MC_STORE_POOL_SIZE];
static StaticSemaphore_t s_batch_sem_buf[MC_BATCH_POOL_SIZE];

static mc_vfs_ops_t s_vfs;
static bool s_meta_dirty_contacts = false;
static bool s_meta_dirty_channels = false;
static bool s_contacts_load_error = false;
static bool s_channels_load_error = false;

/* ---- Этап 4: v2 формат, индексы и дополнительные метаданные чатов ---- */
typedef struct {
    mc_chat_meta_extra_t ex;
    uint32_t generation;      /* поколение состава истории (bump на clear/retention/миграцию, НЕ на append) */
    uint8_t fmt_v2;           /* основной файл истории сейчас v2 */
    uint8_t fmt_known;        /* формат уже классифицирован — hot path без повторного probe-открытия файла */
    uint8_t extra_valid;
} mc_chat_aux_state_t;

static mc_chat_aux_state_t *s_caux = NULL;                    /* PSRAM, параллельно s_contacts по позиции */
static mc_chat_aux_state_t s_chaux[MC_STORE_MAX_CHANNELS];    /* по channel slot (< MC_STORE_MAX_CHANNELS) */
static mc_chat_meta_extra_t *s_meta_c_ex = NULL;              /* PSRAM scratch загрузки контактов */
static mc_chat_meta_extra_t *s_contact_ex_snap = NULL;        /* PSRAM снимок extra контактов для сохранения */
static mc_chat_meta_extra_t s_ch_ex_load[MC_STORE_MAX_CHANNELS];
static mc_chat_meta_extra_t s_ch_ex_snap[MC_STORE_MAX_CHANNELS];
static mc_store_fs_ctx_t s_fs_ctx;
static uint8_t *s_fs_scratch = NULL;                          /* 16 КБ PSRAM для store FS/сканера */
static mc_v2_index_cache_t *s_v2_cache = NULL;
static mc_store_msg_rec_t *s_page_recs = NULL;                /* PSRAM MC_LOAD_STAGING_MAX нейтральных записей */
static uint8_t s_install_salt_bytes[4] = {0};
static bool s_meta_v2_format = false;
static bool s_migrate_v2_runtime = false;
static char s_last_evict_path[MC_STORE_PATH_MAX] = {0};
static uint32_t s_boot_gen_counter = 100u;


static void *store_fs_alloc_psram(void *ud, uint32_t size)
{
    (void)ud;
    return heap_caps_malloc(size ? size : 1u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void store_fs_free_psram(void *ud, void *ptr)
{
    (void)ud;
    heap_caps_free(ptr);
}

static int64_t store_fs_get_free_bytes(void *ud)
{
    (void)ud;
    uint64_t total_b = 0, free_b = 0;
    if (esp_vfs_fat_info("/sdcard", &total_b, &free_b) != ESP_OK) return -1;
    if (free_b > INT64_MAX) return INT64_MAX;
    return (int64_t)free_b;
}

static inline TickType_t ms_to_ticks_ceil(uint32_t ms)
{
    return (TickType_t)((ms + portTICK_PERIOD_MS - 1u) / portTICK_PERIOD_MS);
}

/* Шаг 4.6 / P7: выбранный вариант проверки места — фиксированный минимум >= 4 МБ свободно на SD
 * (плюс пер-чатовая проверка с запасом 20% в mc_v2_migrate_chat перед каждой историей). */
#define MC_V2_MIGRATE_MIN_FREE_BYTES  (4ULL * 1024ULL * 1024ULL)

static bool store_v2_space_gate_ok(const char *context)
{
    if (!s_fs_ctx.get_free_bytes) return true; /* неизвестно — пер-чатовые проверки решат */
    int64_t free_b = s_fs_ctx.get_free_bytes(s_fs_ctx.free_ud);
    if (free_b < 0) {
        ESP_LOGW(TAG, "v2 space gate: free bytes unknown (%s) — per-chat check applies", context ? context : "");
        return true;
    }
    ESP_LOGI(TAG, "v2 space gate (%s): SD free=%llu MiB (min=4 MiB)",
             context ? context : "", (unsigned long long)((uint64_t)free_b / (1024ULL * 1024ULL)));
    if ((uint64_t)free_b < MC_V2_MIGRATE_MIN_FREE_BYTES) {
        ESP_LOGE(TAG, "v2 migration DISABLED for session: insufficient SD free space (P7 v1 compat)");
        s_migrate_v2_runtime = false;
        return false;
    }
    return true;
}

static mc_store_fs_ctx_t *fs_ctx(void)
{
    s_fs_ctx.vfs = &s_vfs;
    return &s_fs_ctx;
}

/* ACL background sync state (worker mc_acl_task, вне storage_task и s_storage_mutex) */
static SemaphoreHandle_t s_acl_wake_sem = NULL;
static StaticSemaphore_t s_acl_wake_sem_buf;
static SemaphoreHandle_t s_acl_pass_mutex = NULL;
static StaticSemaphore_t s_acl_pass_mutex_buf;
static TaskHandle_t s_acl_task_handle = NULL;
static volatile bool s_acl_dirty = false;
static volatile uint32_t s_contact_list_gen = 1;

typedef struct {
    uint8_t pub_key[MC_STORE_PUB_KEY_LEN];
    uint8_t type;
    uint8_t usable;
} mc_acl_snap_item_t;
static mc_acl_snap_item_t *s_acl_snap = NULL;

static bool s_inited = false;
static mc_identity_t s_identity;
static uint8_t s_auto_add_mode = MC_AUTO_ADD_ALL;
static uint8_t s_hash_size = 1;
static uint8_t s_scope_key[16] = {0};
static char    s_scope_name[MC_SCOPE_NAME_LEN] = {0};
static char    s_known_regions[MC_MAX_KNOWN_REGIONS][MC_SCOPE_NAME_LEN];
static int     s_known_region_count = 0;
#define MC_TXT_MSG_HASH_SIZE 1

static meshcore_new_msg_callback_t s_new_msg_callback = NULL;
static meshcore_advert_callback_t s_advert_callback = NULL;
static void *s_advert_callback_user_data = NULL;
static meshcore_storage_client_hook_t s_client_hook = NULL;
static void *s_client_hook_user_data = NULL;

#define MC_SEEN_TABLE_SIZE 128
#define MC_HASH_SIZE 8
static uint8_t s_seen_hashes[MC_SEEN_TABLE_SIZE][MC_HASH_SIZE];
static int s_seen_next = 0;

static esp_timer_handle_t s_save_timer = NULL;
static bool s_save_pending = false;

static volatile bool s_retention_busy = false;

/* Scratch только для storage_task (одна задача-исполнитель -> без malloc на hot path) */
static uint8_t s_ingest_dec_buf[256];

/* ---- Forward declarations ---- */
static void save_identity_now(void);
static esp_err_t save_contacts_now(void);
static esp_err_t save_channels_now(void);
static esp_err_t save_dirty_now(void);
static void contact_msg_path(const mc_contact_t *c, char *buf, size_t buflen);
static void channel_msg_path(uint8_t slot, char *buf, size_t buflen);
static bool contact_has_usable_pubkey(const mc_contact_t *c);
static bool add_region_internal(const char *bare_name);
static int normalize_scope_input(const char *input, bool allow_inherit, char *bare_out, size_t bare_size);
static bool scope_key_nonzero(const uint8_t key[16]);
static uint32_t meshcore_timestamp(void);
static int find_contact_index_by_full_key_locked(const uint8_t *pub_key32);
static void store_ingest_batch(int bidx, const uint8_t *data, uint16_t data_len,
                               uint16_t *out_cb, uint16_t *out_items,
                               uint16_t *out_store_err, uint16_t *item_results, uint16_t max_ir);
static esp_err_t store_append_outgoing_from_slot(int slot_idx, uint32_t *out_seq, uint64_t *out_uid);
static mc_ingest_result_t store_ingest_from_slot(int slot_idx, uint8_t *out_ptype);
static esp_err_t store_clear_chat_inplace(int slot_idx);
static int store_add_contact_from_slot(int slot_idx, esp_err_t *out_err);
static esp_err_t store_remove_contact_at(int contact_idx, bool *not_found);
static esp_err_t store_clear_all_contacts(void);
static int store_clean_retention_inplace(uint8_t slot, uint32_t cutoff_ts);
static void mc_acl_task(void *arg);
static int remove_channel_on_store(uint8_t channel_slot);
static esp_err_t mark_chat_read_on_store(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                         bool all, uint32_t last_read_seq);
static int load_by_seq_on_store(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot, uint32_t seq);
static int update_msg_status_on_store(const char *path, uint64_t record_uid, uint32_t seq, uint8_t new_status, int8_t new_reason, int *out_seq);
static int do_clear_chat_on_store(bool is_contact, int contact_idx, uint8_t channel_slot);
static void recover_deleting_at_boot(void);

static int find_contact_index_by_prefix_locked(const uint8_t *prefix6);
static int mc_aes128_decrypt(const uint8_t *key, uint8_t *dest, const uint8_t *src, int src_len);
static int mc_mac_then_decrypt(const uint8_t *secret, uint8_t *dest, const uint8_t *src, int src_len);
static int mc_aes128_encrypt(const uint8_t *key, uint8_t *dest, const uint8_t *src, int src_len);
static int mc_encrypt_then_mac(const uint8_t *secret32, uint8_t *dest, const uint8_t *src, int src_len);
static uint16_t mc_calc_transport_code(const uint8_t key[16], uint8_t ptype, const uint8_t *payload, uint8_t payload_len);
static int parse_raw_header(const uint8_t *raw, uint8_t len, uint8_t *ptype, uint8_t *route,
                            uint8_t *path_len_out, bool *has_tc);
static void identity_update_derived(void);
static void load_identity(void);
static void schedule_save_contacts(bool urgent);

static bool on_store_task(void)
{
    return s_storage_task_handle != NULL && xTaskGetCurrentTaskHandle() == s_storage_task_handle;
}

bool meshcore_storage_on_store_task(void) { return on_store_task(); }
bool meshcore_storage_sd_is_mounted(void) { return mc_sd_power_is_mounted(); }

static void acl_request_sync(void)
{
    __atomic_store_n(&s_acl_dirty, true, __ATOMIC_RELAXED);
    if (s_acl_wake_sem) xSemaphoreGive(s_acl_wake_sem);
}

static size_t utf8_char_len(uint8_t lead)
{
    if ((lead & 0x80) == 0x00) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

static size_t utf8_safe_prefix_len_n(const char *s, size_t max_bytes)
{
    if (!s) return 0;
    size_t used = 0;
    while (used < max_bytes && s[used] != '\0') {
        size_t clen = utf8_char_len((uint8_t)s[used]);
        if (used + clen > max_bytes) break;
        bool full = true;
        for (size_t i = 1; i < clen; ++i) {
            uint8_t b = (uint8_t)s[used + i];
            if (b == 0 || (b & 0xC0) != 0x80) { full = false; break; }
        }
        if (!full) break;
        used += clen;
    }
    return used;
}

static bool contact_has_usable_pubkey(const mc_contact_t *c)
{
    if (!c) return false;
    bool any_nonzero = false;
    for (int i = 0; i < MC_STORE_PUB_KEY_LEN; i++) {
        if (c->pub_key[i] != 0) { any_nonzero = true; break; }
    }
    if (!any_nonzero) return false;
    for (int i = MC_STORE_PUBKEY_PREFIX_LEN; i < MC_STORE_PUB_KEY_LEN; i++) {
        if (c->pub_key[i] != 0) return true;
    }
    return false;
}

/* seen_check и seen_mark разделены: mark вызывается только при OK/SKIP, никогда при RETRY_STORAGE. */
static bool seen_check_and_hash(const uint8_t *raw, uint8_t raw_len, int payload_off, uint8_t out_hash[8])
{
    memset(out_hash, 0, 8);
    uint8_t ptype = mc_get_payload_type(raw[0]);
    int plen = raw_len - payload_off;
    if (plen <= 0) return false;
    if (plen > 256) plen = 256;

    mbedtls_sha256_context ctx;
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, &ptype, 1);
    mbedtls_sha256_update(&ctx, &raw[payload_off], plen);
    uint8_t sha_out[32];
    mbedtls_sha256_finish(&ctx, sha_out);
    memcpy(out_hash, sha_out, MC_HASH_SIZE);

    for (int i = 0; i < MC_SEEN_TABLE_SIZE; i++) {
        if (memcmp(sha_out, s_seen_hashes[i], MC_HASH_SIZE) == 0) return true;
    }
    return false;
}

static void seen_mark_hash(const uint8_t hash8[8])
{
    memcpy(s_seen_hashes[s_seen_next], hash8, MC_HASH_SIZE);
    s_seen_next = (s_seen_next + 1) % MC_SEEN_TABLE_SIZE;
}

void meshcore_storage_note_tx_packet_seen(const uint8_t *raw, uint8_t raw_len)
{
    /* Помечаем наш переданный в эфир пакет в seen-таблице payload-хешей: при ретрансляции
     * соседями нашего flood (путь меняется, payload тот же) LP/HP не запишет собственное эхо
     * второй раз как входящее сообщение. Работает только с RAM, вызывается из TX worker. */
    if (!s_inited || !raw || raw_len < 3) return;
    uint8_t ptype = 0, route = 0, path_len = 0;
    bool has_tc = false;
    int payload_off = parse_raw_header(raw, raw_len, &ptype, &route, &path_len, &has_tc);
    if (payload_off < 0 || (ptype != MC_TYPE_GRP_TXT && ptype != MC_TYPE_TXT_MSG)) return;

    uint8_t hash8[MC_HASH_SIZE];
    (void)seen_check_and_hash(raw, raw_len, payload_off, hash8); /* вычисляет out_hash в любом случае */
    if (s_storage_mutex && xSemaphoreTake(s_storage_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        seen_mark_hash(hash8);
        xSemaphoreGive(s_storage_mutex);
    }
}

static void ensure_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) mkdir(path, 0755);
}

static uint32_t now_sec(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

static uint32_t meshcore_timestamp(void)
{
    volatile uint64_t *ts_ptr = (volatile uint64_t *)((uintptr_t)&ulp_meshcore_shared + offsetof(meshcore_shared_t, lp_timestamp));
    uint64_t ts = *ts_ptr;
    if (ts > 0) return (uint32_t)ts;
    return now_sec();
}

uint32_t meshcore_storage_get_unix_timestamp(void)
{
    return meshcore_timestamp();
}

static void prefix_to_hex(const uint8_t *prefix, char *hex, size_t hex_size)
{
    for (int i = 0; i < MC_STORE_PUBKEY_PREFIX_LEN && (size_t)(i * 2 + 2) < hex_size; i++) {
        snprintf(&hex[i * 2], 3, "%02x", prefix[i]);
    }
}

static void contact_msg_path(const mc_contact_t *c, char *buf, size_t buflen)
{
    char hex[16];
    prefix_to_hex(c->pub_key_prefix, hex, sizeof(hex));
    snprintf(buf, buflen, "%s/chat/%s.bin", MC_TEST_DIR_BASE, hex);
}

static void channel_msg_path(uint8_t slot, char *buf, size_t buflen)
{
    snprintf(buf, buflen, "%s/chan/%u.bin", MC_TEST_DIR_BASE, (unsigned)slot);
}

/* ---- Atomic meta save / load with quarantine (только storage_task или однопоточный init) ---- */

static esp_err_t save_contacts_now(void)
{
    if (!s_contacts || !s_contact_snap || !s_contact_ex_snap) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    int count = s_contact_count;
    if (count < 0) count = 0;
    if (count > MC_STORE_MAX_CONTACTS) count = MC_STORE_MAX_CONTACTS;
    if (count > 0) {
        memcpy(s_contact_snap, s_contacts, (size_t)count * sizeof(mc_contact_t));
        for (int i = 0; i < count; i++) {
            if (s_caux[i].extra_valid) s_contact_ex_snap[i] = s_caux[i].ex;
            else s_contact_ex_snap[i].stored_count = s_contacts[i].total_msgs,
                 s_contact_ex_snap[i].next_seq = (uint32_t)s_contacts[i].total_msgs + 1u,
                 s_contact_ex_snap[i].last_read_seq = 0,
                 s_contact_ex_snap[i].unread_count = s_contacts[i].unread_count;
        }
    }
    s_meta_dirty_contacts = false;
    xSemaphoreGive(s_storage_mutex);

    if (mc_fs_meta_save_contacts(fs_ctx(), contacts_meta_path(), s_contact_snap, s_contact_ex_snap,
                                 count, s_meta_v2_format) != MC_STORE_OK) {
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
        s_meta_dirty_contacts = true;
        xSemaphoreGive(s_storage_mutex);
        MC_DIAG_INC(storage_write_errors);
        MC_DIAG_INC(storage_meta_save_errors);
        g_mc_diag.sd_last_err = errno;
        ESP_LOGE(TAG, "meta save failed path=%s errno=%d", contacts_meta_path(), errno);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t save_channels_now(void)
{
    static mc_channel_t s_ch_snap[MC_STORE_MAX_CHANNELS];
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    int count = s_channel_count;
    if (count < 0) count = 0;
    if (count > MC_STORE_MAX_CHANNELS) count = MC_STORE_MAX_CHANNELS;
    if (count > 0) memcpy(s_ch_snap, s_channels, (size_t)count * sizeof(mc_channel_t));
    for (int slot = 0; slot < MC_STORE_MAX_CHANNELS; slot++) s_ch_ex_snap[slot] = s_chaux[slot].ex;
    s_meta_dirty_channels = false;
    xSemaphoreGive(s_storage_mutex);

    if (mc_fs_meta_save_channels(fs_ctx(), channels_meta_path(), s_ch_snap, s_ch_ex_snap, count, s_meta_v2_format) != MC_STORE_OK) {
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
        s_meta_dirty_channels = true;
        xSemaphoreGive(s_storage_mutex);
        MC_DIAG_INC(storage_write_errors);
        MC_DIAG_INC(storage_meta_save_errors);
        g_mc_diag.sd_last_err = errno;
        ESP_LOGE(TAG, "meta save failed channels errno=%d", errno);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t flush_dirty_meta_now(void)
{
    bool dc, dch;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    dc = s_meta_dirty_contacts;
    dch = s_meta_dirty_channels;
    xSemaphoreGive(s_storage_mutex);

    esp_err_t r1 = dc ? save_contacts_now() : ESP_OK;
    esp_err_t r2 = dch ? save_channels_now() : ESP_OK;

    /* Завершение .deleting вытесненного контакта строго ПОСЛЕ сохранения списка без него */
    if (s_last_evict_path[0]) {
        mc_fs_delete_finish(fs_ctx(), s_last_evict_path, r1 == ESP_OK);
        if (r1 == ESP_OK) {
            char v1bak[MC_STORE_PATH_MAX];
            if (mc_fs_path_suffix(s_last_evict_path, ".v1bak", v1bak, sizeof(v1bak)) == 0) mc_fs_remove_file(fs_ctx(), v1bak);
        }
        s_last_evict_path[0] = '\0';
    }
    return (r1 != ESP_OK) ? r1 : r2;
}

static esp_err_t save_dirty_now(void)
{
    return flush_dirty_meta_now();
}

static void save_identity_now(void)
{
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    mc_identity_t id = s_identity;
    uint8_t aam = s_auto_add_mode, hs = s_hash_size;
    xSemaphoreGive(s_storage_mutex);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "name", id.name);
    nvs_set_blob(h, "pub_key", id.pub_key, MC_STORE_PUB_KEY_LEN);
    nvs_set_blob(h, "prv_key", id.prv_key, MC_STORE_PRV_KEY_LEN);
    nvs_set_u8(h, "auto_add", aam);
    nvs_set_u8(h, "hash_size", hs);
    nvs_commit(h);
    nvs_close(h);
}

static void load_contacts_ex(bool *out_is_v2)
{
    bool is_v2 = false;
    s_contact_count = 0;
    memset(s_contacts, 0, sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS);
    if (s_caux) memset(s_caux, 0, sizeof(mc_chat_aux_state_t) * MC_STORE_MAX_CONTACTS);
    int cnt = 0;
    int vr = mc_fs_meta_load_contacts(fs_ctx(), contacts_meta_path(), s_contacts, s_meta_c_ex,
                                      MC_STORE_MAX_CONTACTS, &cnt, &is_v2);
    if (out_is_v2) *out_is_v2 = is_v2;

    if (vr == MC_FS_REC_MAIN || vr == MC_FS_REC_FROM_TMP || vr == MC_FS_REC_FROM_BAK) {
        s_contact_count = cnt;
        for (int i = 0; i < cnt && i < MC_STORE_MAX_CONTACTS; i++) {
            if (s_caux) {
                s_caux[i].ex = s_meta_c_ex[i];
                s_caux[i].extra_valid = 1;
                s_caux[i].generation = ++s_boot_gen_counter;
            }
        }
        s_contacts_load_error = false;
        if (is_v2) s_meta_v2_format = true;
        if (vr != MC_FS_REC_MAIN) {
            MC_DIAG_INC(meta_bak_recoveries);
            ESP_LOGW(TAG, "contacts.bin recovered (vr=%d, %d items, meta_rec_from_bak=%lu)", vr, cnt,
                     (unsigned long)s_fs_ctx.meta_recovery_from_bak);
            save_contacts_now();
        } else {
            ESP_LOGI(TAG, "contacts.bin loaded: %d contacts (fmt_v2=%d)", cnt, (int)is_v2);
        }
    } else if (vr == MC_FS_REC_DEGRADED) {
        s_contacts_load_error = true;
        ESP_LOGE(TAG, "contacts.bin CORRUPT and no valid .tmp/.bak: DEGRADED (nothing written over data)");
    } else {
        s_contacts_load_error = false;
        ESP_LOGI(TAG, "contacts.bin absent (first boot)");
    }
}

static void load_channels_ex(bool *out_is_v2)
{
    bool is_v2 = false;
    s_channel_count = 0;
    memset(s_channels, 0, sizeof(s_channels));
    memset(s_ch_ex_load, 0, sizeof(s_ch_ex_load));
    memset(s_chaux, 0, sizeof(s_chaux));
    for (int slot = 0; slot < MC_STORE_MAX_CHANNELS; slot++) {
        s_chaux[slot].ex.next_seq = 1;
        s_chaux[slot].generation = ++s_boot_gen_counter;
    }
    int cnt = 0;
    int vr = mc_fs_meta_load_channels(fs_ctx(), channels_meta_path(), s_channels, s_ch_ex_load,
                                      MC_STORE_MAX_CHANNELS, &cnt, &is_v2);
    if (out_is_v2) *out_is_v2 = is_v2;

    if (vr == MC_FS_REC_MAIN || vr == MC_FS_REC_FROM_TMP || vr == MC_FS_REC_FROM_BAK) {
        int w = 0;
        int dropped = 0;
        for (int i = 0; i < cnt; i++) {
            const mc_channel_t *ch = &s_channels[i];
            bool valid = (ch->index < MC_STORE_MAX_CHANNELS) &&
                         (ch->psk_len == 16 || ch->psk_len == 32);
            size_t nlen = strnlen(ch->name, MC_STORE_MAX_NAME);
            if (nlen == 0 || nlen >= MC_STORE_MAX_NAME) valid = false;
            for (size_t k = 0; valid && k < nlen; k++) {
                unsigned char c = (unsigned char)ch->name[k];
                if (c < 0x20 || c == 0x7F) valid = false;
            }
            size_t slen = strnlen(ch->scope, MC_SCOPE_NAME_LEN);
            if (slen >= MC_SCOPE_NAME_LEN) valid = false;
            for (size_t k = 0; valid && k < slen; k++) {
                unsigned char c = (unsigned char)ch->scope[k];
                if (c < 0x20 || c == 0x7F) valid = false;
            }
            if (valid) {
                uint8_t sha[32];
                mbedtls_sha256(ch->psk, ch->psk_len, sha, 0);
                if (ch->hash != sha[0]) valid = false;
            }
            for (int j = 0; valid && j < w; j++) {
                if (s_channels[j].index == ch->index) valid = false;
            }
            if (!valid) {
                dropped++;
                continue;
            }
            if (w != i) memcpy(&s_channels[w], ch, sizeof(mc_channel_t));
            w++;
        }
        s_channel_count = w;
        if (w < cnt) memset(&s_channels[w], 0, (size_t)(cnt - w) * sizeof(mc_channel_t));
        for (int i = 0; i < w; i++) {
            uint8_t slot = s_channels[i].index;
            s_chaux[slot].ex = s_ch_ex_load[slot];
            s_chaux[slot].extra_valid = 1;
        }
        if (dropped > 0) {
            ESP_LOGW(TAG, "channels.bin: dropped %d invalid/duplicate channel records, kept %d — saving clean metadata",
                     dropped, w);
        }
        s_channels_load_error = false;
        if (is_v2) s_meta_v2_format = true;
        if (dropped > 0) {
            if (save_channels_now() == ESP_OK) {
                ESP_LOGI(TAG, "channels.bin clean rewrite saved: %d channels", w);
            } else {
                ESP_LOGE(TAG, "channels.bin clean rewrite failed");
            }
        }
        if (vr != MC_FS_REC_MAIN) {
            MC_DIAG_INC(meta_bak_recoveries);
            ESP_LOGW(TAG, "channels.bin recovered (vr=%d, %d items)", vr, cnt);
            if (dropped == 0) save_channels_now();
        } else {
            ESP_LOGI(TAG, "channels.bin loaded: %d channels (fmt_v2=%d)", w, (int)is_v2);
        }
    } else if (vr == MC_FS_REC_DEGRADED) {
        s_channels_load_error = true;
        ESP_LOGE(TAG, "channels.bin CORRUPT and no valid .tmp/.bak: DEGRADED (nothing written over data)");
    } else {
        s_channels_load_error = false;
        ESP_LOGI(TAG, "channels.bin absent (first boot)");
    }
}

static void load_contacts(void) { load_contacts_ex(NULL); }
static void load_channels(void) { load_channels_ex(NULL); }

static uint32_t s_load_out_gen = 1u;

/* ---- Pool primitives (state под s_pool_mutex, никаких malloc/семафоров на вызов) ---- */

static uint16_t s_next_gen_common = 0;
static uint16_t s_next_gen_batch = 0;

static uint16_t next_gen_locked(uint16_t *ctr)
{
    uint16_t g = (uint16_t)(*ctr + 1u);
    if (g == 0) g = 1;
    *ctr = g;
    return g;
}

static int common_slot_acquire(mc_storage_cmd_t cmd, uint16_t *out_gen, uint32_t timeout_ms)
{
    if (!s_pool || !s_pool_mutex) return -1;
    uint32_t start_ms = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
    for (;;) {
        if (xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000)) == pdTRUE) {
            int found = -1;
            for (int i = 0; i < MC_STORE_POOL_SIZE; i++) {
                if (s_pool[i].state == MC_SLOT_FREE) {
                    SemaphoreHandle_t sem = s_pool[i].done_sem;
                    memset(&s_pool[i], 0, sizeof(s_pool[i]));
                    s_pool[i].done_sem = sem;
                    s_pool[i].state = MC_SLOT_IN_USE;
                    s_pool[i].cmd = (uint8_t)cmd;
                    s_pool[i].generation = next_gen_locked(&s_next_gen_common);
                    *out_gen = s_pool[i].generation;
                    found = i;
                    break;
                }
            }
            xSemaphoreGive(s_pool_mutex);
            if (found >= 0) return found;
        }
        uint32_t now_ms = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        if ((uint32_t)(now_ms - start_ms) >= timeout_ms) {
            MC_DIAG_INC(storage_backpressure_events);
            return -1;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

static void common_slot_force_free(int idx, uint16_t gen)
{
    if (idx < 0 || idx >= MC_STORE_POOL_SIZE) return;
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    if (s_pool[idx].generation == gen && s_pool[idx].state != MC_SLOT_FREE) {
        s_pool[idx].state = MC_SLOT_FREE;
        xSemaphoreTake(s_pool[idx].done_sem, 0);
    }
    xSemaphoreGive(s_pool_mutex);
}

static esp_err_t common_end_ex(int idx, uint16_t gen, uint32_t timeout_ms, int *out_result, uint32_t *out_total, uint32_t *out_gen)
{
    mc_storage_desc_t d = { (uint16_t)idx, gen };
    if (xQueueSend(s_storage_queue, &d, ms_to_ticks_ceil(1000)) != pdTRUE) {
        common_slot_force_free(idx, gen);
        MC_DIAG_INC(storage_queue_full_rejections);
        MC_DIAG_INC(storage_backpressure_events);
        return ESP_ERR_TIMEOUT;
    }

    SemaphoreHandle_t sem = s_pool[idx].done_sem;
    if (xSemaphoreTake(sem, ms_to_ticks_ceil(timeout_ms)) == pdTRUE) {
        xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
        int res = s_pool[idx].result;
        esp_err_t err = s_pool[idx].err;
        if (out_total) *out_total = s_pool[idx].total_stored;
        if (out_gen) *out_gen = s_pool[idx].out_generation;
        s_pool[idx].state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        if (out_result) *out_result = res;
        return err;
    }

    /* Таймаут ожидания: если store уже завершил — забираем результат и токен, иначе ABANDONED. */
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    uint8_t st = s_pool[idx].state;
    if (st == MC_SLOT_DONE) {
        int res = s_pool[idx].result;
        esp_err_t err = s_pool[idx].err;
        if (out_total) *out_total = s_pool[idx].total_stored;
        if (out_gen) *out_gen = s_pool[idx].out_generation;
        xSemaphoreTake(sem, 0);
        s_pool[idx].state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        if (out_result) *out_result = res;
        return err;
    }
    if (st == MC_SLOT_IN_USE) s_pool[idx].state = MC_SLOT_ABANDONED_WAIT_DONE;
    xSemaphoreGive(s_pool_mutex);

    MC_DIAG_INC(storage_backpressure_events);
    ESP_LOGW(TAG, "store slot %d timeout after %lu ms", idx, (unsigned long)timeout_ms);
    return ESP_ERR_TIMEOUT;
}

static esp_err_t common_end(int idx, uint16_t gen, uint32_t timeout_ms, int *out_result)
{
    return common_end_ex(idx, gen, timeout_ms, out_result, NULL, NULL);
}

static void store_complete_common(int idx, int result, esp_err_t err)
{
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(2000));
    mc_store_slot_t *s = &s_pool[idx];
    if (s->state == MC_SLOT_IN_USE) {
        s->result = result;
        s->err = err;
        s->state = MC_SLOT_DONE;
        xSemaphoreGive(s->done_sem);
    } else if (s->state == MC_SLOT_ABANDONED_WAIT_DONE) {
        s->state = MC_SLOT_FREE;
    }
    xSemaphoreGive(s_pool_mutex);
}

static void store_complete_load(int idx, int n, esp_err_t err)
{
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(2000));
    mc_store_slot_t *s = &s_pool[idx];
    if (s->state == MC_SLOT_IN_USE) {
        if (n > 0 && n <= MC_LOAD_STAGING_MAX && s->out_msgs) {
            memcpy(s->out_msgs, s_load_staging, (size_t)n * sizeof(mc_message_t));
        }
        s->result = n;
        s->err = err;
        s->out_generation = s_load_out_gen;
        s->state = MC_SLOT_DONE;
        xSemaphoreGive(s->done_sem);
    } else if (s->state == MC_SLOT_ABANDONED_WAIT_DONE) {
        /* Вызывающий уже ушёл по таймауту: НЕ трогаем его out_msgs */
        s->state = MC_SLOT_FREE;
    }
    xSemaphoreGive(s_pool_mutex);
}

static void queue_async_meta_nonblock(mc_storage_cmd_t cmd)
{
    if (!s_storage_queue || on_store_task() || !s_inited || !mc_sd_power_is_mounted()) return;
    uint16_t gen = 0;
    int idx = common_slot_acquire(cmd, &gen, 0);
    if (idx < 0) return;
    mc_storage_desc_t d = { (uint16_t)idx, gen };
    if (xQueueSend(s_storage_queue, &d, 0) != pdTRUE) {
        common_slot_force_free(idx, gen);
        MC_DIAG_INC(storage_queue_full_rejections);
    }
}

/* ---- Batch pool (4 слота окна) ---- */

bool meshcore_storage_batch_alloc(int *out_index, uint16_t *out_generation, uint32_t timeout_ms)
{
    if (!s_batch_pool || !s_pool_mutex) return false;
    uint32_t start_ms = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
    for (;;) {
        if (xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000)) == pdTRUE) {
            int found = -1;
            uint16_t g = 0;
            for (int i = 0; i < MC_BATCH_POOL_SIZE; i++) {
                if (s_batch_pool[i].state == MC_SLOT_FREE) {
                    s_batch_pool[i].state = MC_SLOT_IN_USE;
                    s_batch_pool[i].generation = next_gen_locked(&s_next_gen_batch);
                    found = i;
                    g = s_batch_pool[i].generation;
                    break;
                }
            }
            xSemaphoreGive(s_pool_mutex);
            if (found >= 0) {
                *out_index = found;
                *out_generation = g;
                return true;
            }
        }
        uint32_t now_ms = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        if ((uint32_t)(now_ms - start_ms) >= timeout_ms) {
            MC_DIAG_INC(storage_backpressure_events);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

void meshcore_storage_batch_fill(int index, const uint8_t *data, uint16_t data_len,
                                 uint16_t msg_count, uint8_t source)
{
    if (!s_batch_pool || index < 0 || index >= MC_BATCH_POOL_SIZE || !data) return;
    mc_batch_slot_t *b = &s_batch_pool[index];
    if (data_len > MC_DUMP_BUFFER_SIZE) data_len = MC_DUMP_BUFFER_SIZE;
    b->data_len = data_len;
    b->msg_count = msg_count;
    b->source = source;
    b->commit_bytes = 0;
    b->commit_items = 0;
    b->store_err = 0;
    if (data_len > 0) memcpy(b->data, data, data_len);
}

void meshcore_storage_batch_free(int index, uint16_t generation)
{
    /* Только для ещё НЕ отправленных в очередь слотов (ошибка PEEK до submit) */
    if (!s_batch_pool || index < 0 || index >= MC_BATCH_POOL_SIZE) return;
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    mc_batch_slot_t *b = &s_batch_pool[index];
    if (b->generation == generation && b->state != MC_SLOT_FREE) {
        b->state = MC_SLOT_FREE;
        xSemaphoreTake(b->done_sem, 0);
    }
    xSemaphoreGive(s_pool_mutex);
}

esp_err_t meshcore_storage_batch_submit_and_wait(int index, uint16_t generation,
                                                 uint16_t *out_commit_bytes,
                                                 uint16_t *out_commit_items,
                                                 uint16_t *out_store_err,
                                                 uint16_t *out_processed_items,
                                                 uint32_t timeout_ms)
{
    if (!s_batch_pool || index < 0 || index >= MC_BATCH_POOL_SIZE) return ESP_ERR_INVALID_ARG;
    mc_batch_slot_t *b = &s_batch_pool[index];
    mc_storage_desc_t d = { (uint16_t)(MC_BATCH_DESC_FLAG | (uint16_t)index), generation };
    if (xQueueSend(s_storage_queue, &d, ms_to_ticks_ceil(1000)) != pdTRUE) {
        meshcore_storage_batch_free(index, generation);
        MC_DIAG_INC(storage_queue_full_rejections);
        MC_DIAG_INC(storage_backpressure_events);
        return ESP_ERR_TIMEOUT;
    }

    if (xSemaphoreTake(b->done_sem, ms_to_ticks_ceil(timeout_ms)) == pdTRUE) {
        xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
        *out_commit_bytes = b->commit_bytes;
        *out_commit_items = b->commit_items;
        *out_store_err = b->store_err;
        if (out_processed_items) *out_processed_items = b->msg_count;
        b->state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        return ESP_OK;
    }

    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    if (b->state == MC_SLOT_DONE) {
        *out_commit_bytes = b->commit_bytes;
        *out_commit_items = b->commit_items;
        *out_store_err = b->store_err;
        if (out_processed_items) *out_processed_items = b->msg_count;
        xSemaphoreTake(b->done_sem, 0);
        b->state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        return ESP_OK;
    }
    if (b->state == MC_SLOT_IN_USE) b->state = MC_SLOT_ABANDONED_WAIT_DONE;
    xSemaphoreGive(s_pool_mutex);
    MC_DIAG_INC(storage_backpressure_events);
    return ESP_ERR_TIMEOUT;
}

static bool batch_is_active(int bidx)
{
    bool active = true;
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    active = (s_batch_pool[bidx].state == MC_SLOT_IN_USE);
    xSemaphoreGive(s_pool_mutex);
    return active;
}

static void store_complete_batch(int bidx)
{
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(2000));
    mc_batch_slot_t *b = &s_batch_pool[bidx];
    if (b->state == MC_SLOT_IN_USE) {
        b->state = MC_SLOT_DONE;
        xSemaphoreGive(b->done_sem);
    } else if (b->state == MC_SLOT_ABANDONED_WAIT_DONE) {
        b->state = MC_SLOT_FREE;
    }
    xSemaphoreGive(s_pool_mutex);
}

/* ---- Message file read on storage_task ---- */

static void fill_sender_name(uint8_t prefix6[MC_STORE_PUBKEY_PREFIX_LEN], char out[MC_STORE_MAX_NAME])
{
    out[0] = '\0';
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pub_key_prefix, prefix6, MC_STORE_PUBKEY_PREFIX_LEN) == 0) {
            snprintf(out, MC_STORE_MAX_NAME, "%.*s", MC_STORE_MAX_NAME - 1, s_contacts[i].name);
            xSemaphoreGive(s_storage_mutex);
            return;
        }
    }
    xSemaphoreGive(s_storage_mutex);

    char hex[16];
    prefix_to_hex(prefix6, hex, sizeof(hex));
    snprintf(out, MC_STORE_MAX_NAME, "<%s>", hex);
}

static void finish_evict_deleting(esp_err_t meta_err)
{
    if (!s_last_evict_path[0]) return;
    mc_fs_delete_finish(fs_ctx(), s_last_evict_path, meta_err == ESP_OK);
    if (meta_err == ESP_OK) {
        char v1bak[MC_STORE_PATH_MAX];
        if (mc_fs_path_suffix(s_last_evict_path, ".v1bak", v1bak, sizeof(v1bak)) == 0) {
            mc_fs_remove_file(fs_ctx(), v1bak);
        }
    }
    s_last_evict_path[0] = '\0';
}

static void load_install_salt(void)
{
    nvs_handle_t h;
    uint32_t salt = 0;
    bool have = false;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_get_u32(h, "inst_salt", &salt) == ESP_OK && salt != 0) have = true;
        if (!have) {
            while (salt == 0) salt = esp_random();
            if (nvs_set_u32(h, "inst_salt", salt) == ESP_OK && nvs_commit(h) == ESP_OK) have = true;
        }
        nvs_close(h);
    }
    if (!have || salt == 0) {
        /* Fallback на pub_key устройства (стабилен в NVS identity) */
        memcpy(&salt, s_identity.pub_key, 4);
        if (salt == 0) salt = 0x4D43564Du;
    }
    memcpy(s_install_salt_bytes, &salt, 4);
}

static uint64_t compute_incoming_uid_exact(const uint8_t *raw, size_t raw_len, uint64_t ts64)
{
    uint8_t inb[12 + 255];
    if (raw_len > 255) raw_len = 255;
    memcpy(inb, s_install_salt_bytes, 4);
    for (int i = 0; i < 8; i++) inb[4 + i] = (uint8_t)(ts64 >> (8 * i));
    memcpy(inb + 12, raw, raw_len);
    uint8_t sha[32];
    mbedtls_sha256(inb, 12 + raw_len, sha, 0);
    uint64_t uid = 0;
    memcpy(&uid, sha, sizeof(uid));
    return uid ? uid : 1ULL;
}

static uint64_t record_uid_from_parts(const uint8_t *raw, size_t raw_len, uint64_t ts64, bool outgoing, uint32_t request_id)
{
    uint8_t inb[4 + 8 + 4 + 1 + 256];
    if (raw_len > 256) raw_len = 256;
    memcpy(inb, s_install_salt_bytes, 4);
    for (int i = 0; i < 8; i++) inb[4 + i] = (uint8_t)(ts64 >> (8 * i));
    for (int i = 0; i < 4; i++) inb[12 + i] = (uint8_t)(request_id >> (8 * i));
    inb[16] = outgoing ? 1u : 0u;
    memcpy(inb + 17, raw, raw_len);
    uint8_t sha[32];
    mbedtls_sha256(inb, 17 + raw_len, sha, 0);
    uint64_t uid = 0;
    memcpy(&uid, sha, sizeof(uid));
    return uid ? uid : 1ULL;
}

/* Синхронизация RAM-счётчиков и aux из абсолютного снимка store (никаких приращений поверх старого). */
static void apply_abs_counters(bool is_contact, int contact_pos, uint8_t ch_slot, const mc_chat_meta_extra_t *ex)
{
    uint16_t tm = (ex->stored_count > 65535u) ? 65535u : (uint16_t)ex->stored_count;
    uint16_t ur = (ex->unread_count > 65535u) ? 65535u : (uint16_t)ex->unread_count;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_contact && contact_pos >= 0 && contact_pos < s_contact_count) {
        s_contacts[contact_pos].total_msgs = tm;
        s_contacts[contact_pos].unread_count = ur;
        s_contacts[contact_pos].last_read_msg_index = (ex->last_read_seq > 0) ? (ex->last_read_seq - 1u) : 0u;
    } else if (!is_contact) {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == ch_slot) {
                s_channels[i].total_msgs = tm;
                s_channels[i].unread_count = ur;
                s_channels[i].last_read_msg_index = (ex->last_read_seq > 0) ? (ex->last_read_seq - 1u) : 0u;
                break;
            }
        }
    }
    xSemaphoreGive(s_storage_mutex);
}

/* Поиск позиции контакта/канала и построение пути истории (вызывается только на storage_task). */
static int find_chat_pos_and_path_on_store(bool is_dm, const uint8_t *pub_key32, const uint8_t *prefix6,
                                           uint8_t channel_slot, char *path, size_t path_sz)
{
    int pos = -1;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_dm) {
        if (pub_key32) pos = find_contact_index_by_full_key_locked(pub_key32);
        if (pos < 0 && prefix6) pos = find_contact_index_by_prefix_locked(prefix6);
        if (pos >= 0) contact_msg_path(&s_contacts[pos], path, path_sz);
    } else {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == channel_slot) { pos = i; channel_msg_path(channel_slot, path, path_sz); break; }
        }
    }
    xSemaphoreGive(s_storage_mutex);
    return pos;
}

/* Открытие/проверка формата чата + ленивая миграция v1->v2 по политике (только storage_task).
 * Возвращает aux чата, заполняет path, pos (индекс в массиве) и is_contact. */
static mc_chat_aux_state_t *open_chat_aux_on_store(bool is_dm, const uint8_t *pub_key32, const uint8_t *prefix6,
                                                   uint8_t channel_slot, char *path, size_t path_sz,
                                                   int *out_pos)
{
    int pos = find_chat_pos_and_path_on_store(is_dm, pub_key32, prefix6, channel_slot, path, path_sz);
    if (out_pos) *out_pos = pos;
    if (pos < 0) return NULL;
    mc_chat_aux_state_t *aux = is_dm ? &s_caux[pos] : &s_chaux[channel_slot];

    mc_chat_file_fmt_t fmt = MC_CHAT_FMT_V2;
    if (!aux->fmt_known) {
        if (mc_v2_recover_chat_startup(fs_ctx(), path, &fmt) != MC_STORE_OK) {
            ESP_LOGE(TAG, "chat startup recovery failed path=%s — refusing to overwrite", path);
            return NULL;
        }
    } else {
        fmt = aux->fmt_v2 ? MC_CHAT_FMT_V2 : MC_CHAT_FMT_V1;
    }

    if (fmt == MC_CHAT_FMT_V1 && s_migrate_v2_runtime) {
        uint32_t u_v1 = 0, lrm_v1 = 0;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        if (is_dm && pos < s_contact_count) {
            u_v1 = s_contacts[pos].unread_count;
            lrm_v1 = s_contacts[pos].last_read_msg_index;
        } else if (!is_dm) {
            for (int i = 0; i < s_channel_count; i++) {
                if (s_channels[i].index == channel_slot) {
                    u_v1 = s_channels[i].unread_count;
                    lrm_v1 = s_channels[i].last_read_msg_index;
                    break;
                }
            }
        }
        xSemaphoreGive(s_storage_mutex);

        mc_chat_meta_extra_t mex;
        int mrc = mc_v2_migrate_chat(s_v2_cache, fs_ctx(), path, s_install_salt_bytes, u_v1, lrm_v1, &mex, NULL);
        if (mrc == MC_STORE_OK) {
            aux->ex = mex;
            aux->fmt_v2 = 1;
            fmt = MC_CHAT_FMT_V2;
            aux->extra_valid = 1;
            apply_abs_counters(is_dm, pos, channel_slot, &aux->ex);
            if (is_dm) s_meta_dirty_contacts = true; else s_meta_dirty_channels = true;
            if (is_dm) save_contacts_now(); else save_channels_now();
            ESP_LOGI(TAG, "Migrated chat to v2: path=%s stored=%lu next_seq=%lu lrs=%lu",
                     path, (unsigned long)mex.stored_count, (unsigned long)mex.next_seq, (unsigned long)mex.last_read_seq);
        } else {
            static uint32_t s_mig_err_log_cnt = 0;
            s_mig_err_log_cnt++;
            if ((s_mig_err_log_cnt & 0x3Fu) == 1u) {
                ESP_LOGW(TAG, "Chat migration deferred (rc=%d path=%s, staying v1) count=%lu",
                         mrc, path, (unsigned long)s_mig_err_log_cnt);
            }
            fmt = mc_fs_chat_file_format(fs_ctx(), path);
        }
        if (fmt != MC_CHAT_FMT_V2) fmt = MC_CHAT_FMT_V1;
    } else if (fmt == MC_CHAT_FMT_MISSING && s_migrate_v2_runtime) {
        /* Новый чат при включённом v2 создаётся сразу в формате v2 */
        if (mc_fs_v2_write_empty_file(fs_ctx(), path) == MC_STORE_OK) {
            aux->fmt_v2 = 1;
            memset(&aux->ex, 0, sizeof(aux->ex));
            aux->ex.next_seq = 1;
            aux->extra_valid = 1;
            fmt = MC_CHAT_FMT_V2;
        }
    }

    aux->fmt_v2 = (fmt == MC_CHAT_FMT_V2) ? 1 : 0;
    aux->fmt_known = 1;

    if (aux->fmt_v2) {
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, aux->ex.next_seq, aux->ex.last_read_seq, &idx) == MC_STORE_OK) {
            aux->ex.stored_count = idx->stored_count;
            aux->ex.next_seq = idx->next_seq;
            aux->ex.last_read_seq = idx->last_read_seq;
            aux->ex.unread_count = idx->unread_count;
            aux->extra_valid = 1;
            aux->generation = idx->generation;
            /* Абсолютная сверка RAM-счётчиков с реальным содержимым файла (без гарантированной записи на SD до следующего flush) */
            apply_abs_counters(is_dm, pos, channel_slot, &aux->ex);
        } else {
            aux->fmt_known = 0;
            return NULL; /* битый/недоступный основной — не молчаливая пустышка */
        }
    } else {
        /* v1: extra синхронизировано из RAM */
        uint16_t tm = 0, ur = 0;
        uint32_t lri = 0;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
        if (is_dm && pos < s_contact_count) { tm = s_contacts[pos].total_msgs; ur = s_contacts[pos].unread_count; lri = s_contacts[pos].last_read_msg_index; }
        else if (!is_dm && pos < s_channel_count) { tm = s_channels[pos].total_msgs; ur = s_channels[pos].unread_count; lri = s_channels[pos].last_read_msg_index; }
        xSemaphoreGive(s_storage_mutex);
        aux->ex.stored_count = tm;
        aux->ex.next_seq = (uint32_t)tm + 1u;
        aux->ex.unread_count = ur;
        aux->ex.last_read_seq = (tm == 0 || ur == 0) ? ((tm == 0) ? 0u : (uint32_t)tm) : (lri + 1u);
        aux->extra_valid = 1;
    }
    return aux;
}

typedef struct {
    uint32_t timestamp;
    uint64_t record_uid;
    uint8_t is_outgoing;
    uint8_t status;
    int8_t snr;
    uint8_t path_len_enc;
    uint8_t sender_prefix[6];
    uint8_t path_bytes[MC_MAX_PATH_SIZE];
    char text[MC_STORE_MAX_MSG_TEXT];
    uint16_t text_len;
} chat_msg_fields_t;

/* Унифицированная допись одного сообщения на storage_task. Заполняет out_msg (msg_index, seq, record_uid). */
static esp_err_t append_chat_msg_on_store(const char *path, mc_chat_aux_state_t *aux, bool is_dm, int pos, uint8_t ch_slot,
                                          const chat_msg_fields_t *f, uint64_t salt_id,
                                          mc_message_t *out_msg, bool *out_dup)
{
    if (out_dup) *out_dup = false;
    memset(out_msg, 0, sizeof(*out_msg));

    if (aux->fmt_v2) {
        /* Pre-open индекса с метаданными next_seq/last_read_seq (если уже открыт — no-op) */
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, aux->ex.next_seq, aux->ex.last_read_seq, &idx) != MC_STORE_OK) {
            MC_DIAG_INC(storage_write_errors);
            return ESP_FAIL;
        }
        mc_v2_append_item_t it;
        memset(&it, 0, sizeof(it));
        it.record_uid = f->record_uid ? f->record_uid : salt_id;
        it.timestamp = f->timestamp;
        it.is_outgoing = f->is_outgoing;
        it.status = f->status;
        it.snr = f->snr;
        it.path_len_enc = f->path_len_enc;
        memcpy(it.sender_prefix, f->sender_prefix, 6);
        memcpy(it.path_bytes, f->path_bytes, MC_MAX_PATH_SIZE);
        it.text = f->text;
        it.text_len = f->text_len;

        mc_v2_append_batch_result_t br;
        int rc = mc_v2_append_batch(s_v2_cache, fs_ctx(), path, &it, 1,
                                    CONFIG_MESHOK_MC_APPEND_CHECKPOINT_ITEMS, &br);
        if (rc != MC_STORE_OK || br.code != MC_STORE_OK || br.handled_count != 1) {
            MC_DIAG_INC(storage_write_errors);
            MC_DIAG_INC(storage_retry_events);
            return ESP_FAIL;
        }
        aux->ex.stored_count = br.stored_count;
        aux->ex.next_seq = br.next_seq;
        aux->ex.unread_count = br.unread_count;
        aux->ex.last_read_seq = br.last_read_seq;
        aux->generation = br.generation;
        apply_abs_counters(is_dm, pos, ch_slot, &aux->ex);
        if (is_dm) s_meta_dirty_contacts = true; else s_meta_dirty_channels = true;
        if (it.out_already_present && out_dup) *out_dup = true;

        out_msg->timestamp = f->timestamp;
        out_msg->seq = it.out_seq;
        out_msg->msg_index = (it.out_seq > 0) ? (it.out_seq - 1u) : 0u;
        out_msg->record_uid = it.record_uid;
        out_msg->is_outgoing = (f->is_outgoing != 0);
        out_msg->status = f->status;
        out_msg->snr = f->snr;
        out_msg->path_len_enc = f->path_len_enc;
        memcpy(out_msg->path_bytes, f->path_bytes, MC_MAX_PATH_SIZE);
        size_t tl = (f->text_len < MC_STORE_MAX_MSG_TEXT - 1) ? f->text_len : (MC_STORE_MAX_MSG_TEXT - 1);
        if (tl > 0) memcpy(out_msg->text, f->text, tl);
        out_msg->text[tl] = '\0';
        return ESP_OK;
    }

    /* v1 режим совместимости (файл ещё не мигрирован): msg_index = текущий total_msgs */
    uint16_t cur_total = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (is_dm && pos < s_contact_count) cur_total = s_contacts[pos].total_msgs;
    else if (!is_dm && pos < s_channel_count) cur_total = s_channels[pos].total_msgs;
    xSemaphoreGive(s_storage_mutex);

    mc_stored_msg_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.timestamp = f->timestamp;
    hdr.msg_index = cur_total;
    hdr.is_outgoing = f->is_outgoing;
    hdr.status = f->status;
    hdr.snr = f->snr;
    hdr.text_len = (uint8_t)((f->text_len < MC_STORE_MAX_MSG_TEXT - 1) ? f->text_len : (MC_STORE_MAX_MSG_TEXT - 1));
    memcpy(hdr.sender_prefix, f->sender_prefix, 6);
    memcpy(hdr.path_bytes, f->path_bytes, MC_MAX_PATH_SIZE);

    if (mc_fs_v1_append(fs_ctx(), path, &hdr, f->text, hdr.text_len) != MC_STORE_OK) {
        MC_DIAG_INC(storage_write_errors);
        MC_DIAG_INC(storage_retry_events);
        g_mc_diag.sd_last_err = errno;
        return ESP_FAIL;
    }

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_dm && pos < s_contact_count) {
        if (s_contacts[pos].total_msgs != UINT16_MAX) s_contacts[pos].total_msgs++;
        if (!f->is_outgoing && s_contacts[pos].unread_count != UINT16_MAX) s_contacts[pos].unread_count++;
        s_meta_dirty_contacts = true;
    } else if (!is_dm) {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == ch_slot) {
                if (s_channels[i].total_msgs != UINT16_MAX) s_channels[i].total_msgs++;
                if (!f->is_outgoing && s_channels[i].unread_count != UINT16_MAX) s_channels[i].unread_count++;
                s_meta_dirty_channels = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_storage_mutex);

    aux->ex.stored_count = (uint32_t)cur_total + 1u;
    aux->ex.next_seq = (uint32_t)cur_total + 2u;
    out_msg->timestamp = f->timestamp;
    out_msg->msg_index = hdr.msg_index;
    out_msg->seq = hdr.msg_index + 1u;
    out_msg->record_uid = 0;
    out_msg->is_outgoing = (f->is_outgoing != 0);
    out_msg->status = f->status;
    out_msg->snr = f->snr;
    out_msg->path_len_enc = f->path_len_enc;
    memcpy(out_msg->path_bytes, f->path_bytes, MC_MAX_PATH_SIZE);
    if (hdr.text_len > 0) memcpy(out_msg->text, f->text, hdr.text_len);
    out_msg->text[hdr.text_len] = '\0';
    return ESP_OK;
}

/* Конвертация нейтральных записей в s_load_staging (sender_name разрешается ПОСЛЕ закрытия файла store). */
static int copy_recs_to_msg_staging(int n, int max_msgs)
{
    if (n < 0) n = 0;
    if (n > max_msgs) n = max_msgs;
    for (int i = 0; i < n; i++) {
        const mc_store_msg_rec_t *r = &s_page_recs[i];
        mc_message_t *m = &s_load_staging[i];
        memset(m, 0, sizeof(*m));
        m->timestamp = r->timestamp;
        m->msg_index = r->msg_index;
        m->seq = r->seq ? r->seq : (r->msg_index + 1u);
        m->record_uid = r->record_uid;
        m->reason = r->reason;
        m->is_outgoing = (r->is_outgoing != 0);
        m->status = r->status;
        m->snr = r->snr;
        m->path_len_enc = r->path_len_enc;
        memcpy(m->path_bytes, r->path_bytes, MC_MAX_PATH_SIZE);
        memcpy(m->text, r->text, sizeof(m->text) - 1);
        m->text[MC_STORE_MAX_MSG_TEXT - 1] = '\0';
        uint8_t any = 0;
        for (int k = 0; k < 6; k++) any |= r->sender_prefix[k];
        if (any != 0) fill_sender_name((uint8_t *)r->sender_prefix, m->sender_name);
    }
    return n;
}

static uint32_t generation_for_aux(mc_chat_aux_state_t *aux)
{
    if (!aux) return 1u;
    if (aux->generation == 0) aux->generation = ++s_boot_gen_counter;
    return aux->generation;
}

static void touch_chat_aux_invalidate(mc_chat_aux_state_t *aux)
{
    if (!aux) return;
    aux->generation = ++s_boot_gen_counter;
}

/* Чтение страницы на storage_task. Возвращает число записей (>=0) или -3 (CURSOR_STALE) / -1 (ошибка). */
static int load_chat_page_on_store(bool is_dm, const uint8_t *pub_key32, const uint8_t *prefix6,
                                   uint8_t channel_slot, const char *path_hint, int max_msgs,
                                   uint32_t offset_from_newest, uint32_t expected_gen,
                                   uint32_t *out_total, int *out_not_found)
{
    if (out_not_found) *out_not_found = 0;
    s_load_out_gen = generation_for_aux(NULL);
    char path[MC_STORE_PATH_MAX];
    int pos = -1;
    mc_chat_aux_state_t *aux = open_chat_aux_on_store(is_dm, pub_key32, prefix6, channel_slot,
                                                      path, sizeof(path), &pos);
    (void)path_hint;
    if (!aux || pos < 0) {
        if (out_not_found) *out_not_found = 1;
        return -1;
    }
    mc_chat_index_t *v2idx = NULL;
    uint32_t gen = aux->generation;
    if (aux->fmt_v2) {
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, aux->ex.next_seq, aux->ex.last_read_seq, &v2idx) == MC_STORE_OK && v2idx) {
            gen = v2idx->generation;
            aux->generation = gen;
        }
    }
    s_load_out_gen = gen;

    if (expected_gen != 0 && expected_gen != gen) {
        if (out_total) *out_total = aux->ex.stored_count;
        return -3;
    }

    int n = 0;
    if (aux->fmt_v2) {
        uint16_t cnt = 0;
        uint32_t tot = 0, gout = gen;
        int rc = mc_v2_read_page(s_v2_cache, fs_ctx(), path, offset_from_newest, (uint16_t)max_msgs,
                                 expected_gen, aux->ex.next_seq, aux->ex.last_read_seq,
                                 s_page_recs, &cnt, &tot, &gout);
        aux->generation = gout;
        s_load_out_gen = gout;
        if (out_total) *out_total = tot;
        if (rc == MC_STORE_ERR_CURSOR_STALE) return -3;
        if (rc != MC_STORE_OK) { mc_fs_note_error(fs_ctx(), MC_FS_LATCH_IO_WRITE); return -1; }
        n = copy_recs_to_msg_staging(cnt, max_msgs);
    } else {
        int produced = 0;
        uint32_t tot = 0;
        if (mc_fs_v1_read_page(fs_ctx(), path, true, 0, offset_from_newest, max_msgs,
                               s_page_recs, &produced, &tot) != MC_STORE_OK) {
            return -1;
        }
        if (out_total) *out_total = tot;
        n = copy_recs_to_msg_staging(produced, max_msgs);
    }
    return n;
}

/* Чтение страницы со смещением от начала (legacy load_*_with_offset) через store_task. */
static int load_msgs_offset_on_store(const char *path, int max_msgs, int offset)
{
    uint16_t cnt = 0;
    uint32_t tot = 0, gen = 0;
    int n = 0;
    if (mc_fs_chat_file_format(fs_ctx(), path) == MC_CHAT_FMT_V2) {
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, 0, 0, &idx) != MC_STORE_OK || !idx) return 0;
        uint32_t total = idx->count;
        uint32_t off_new = 0;
        if (offset < 0) {
            off_new = 0;
        } else {
            uint64_t end_pos = (uint64_t)(uint32_t)offset + (uint64_t)(uint32_t)max_msgs;
            off_new = (total > end_pos) ? (uint32_t)((uint64_t)total - end_pos) : 0u;
        }
        if (mc_v2_read_page(s_v2_cache, fs_ctx(), path, off_new, (uint16_t)max_msgs, 0, 0, 0,
                            s_page_recs, &cnt, &tot, &gen) != MC_STORE_OK) return 0;
        n = copy_recs_to_msg_staging(cnt, max_msgs);
    } else {
        int produced = 0;
        if (mc_fs_v1_read_page(fs_ctx(), path, offset < 0, offset, 0, max_msgs,
                               s_page_recs, &produced, &tot) != MC_STORE_OK) return 0;
        n = copy_recs_to_msg_staging(produced, max_msgs);
    }
    s_load_out_gen = gen ? gen : s_load_out_gen;
    return n;
}








/* Политика P6: исходящий PENDING из прошлого запуска HP не может оставаться вечным.
 * Вместо стартового сканирования сотен файлов на SD исправляем записи точечно в страницах,
 * которые реально читает UI/клиент, на storage_task и сразу фиксируем статус в v2-файле. */
static int fix_stale_pending_in_staging_on_store(int n, const char *lpath)
{
    if (n <= 0 || !lpath || !lpath[0]) return 0;
    int fixed = 0;
    for (int k = 0; k < n && k < MC_LOAD_STAGING_MAX; k++) {
        mc_message_t *m = &s_load_staging[k];
        if (m->is_outgoing && m->status == MC_MSG_STATUS_PENDING) {
            uint32_t seq0 = m->seq ? m->seq : (m->msg_index + 1u);
            int urc = update_msg_status_on_store(lpath, m->record_uid, 0, MC_MSG_STATUS_FAILED,
                                                 (int8_t)MC_MSG_REASON_REBOOT_OR_SLEEP, NULL);
            if (urc == MC_STORE_OK) {
                m->status = MC_MSG_STATUS_FAILED;
                m->reason = MC_MSG_REASON_REBOOT_OR_SLEEP;
                fixed++;
            } else {
                ESP_LOGW(TAG, "stale PENDING seq=%lu fix failed rc=%d", (unsigned long)seq0, urc);
            }
        }
    }
    return fixed;
}

/* Выполняется строго на storage_task после успешного MOUNT_SD (в т.ч. если SD вернулась
 * после неудачного стартового монтирования — метаданные загружаются с карты, а не перезаписываются пустыми). */
static bool s_store_fs_init_done = false;
static bool s_identity_load_done = false;

static void store_init_fs_on_store_task(void)
{
    if (s_store_fs_init_done || !mc_sd_power_is_mounted()) return;
    ensure_dir(BASE_DIR);
    ensure_dir(CHAT_DIR);
    ensure_dir(CHAN_DIR);
    if (!s_identity_load_done) {
        load_identity();
        load_install_salt();
        s_identity_load_done = true;
    }
    bool c_meta_v2 = false, ch_meta_v2 = false;
    load_contacts_ex(&c_meta_v2);
    load_channels_ex(&ch_meta_v2);
    s_meta_v2_format = c_meta_v2 || ch_meta_v2;
    recover_deleting_at_boot();
    if (s_migrate_v2_runtime && store_v2_space_gate_ok("storage init")) {
        s_meta_v2_format = true;
    }
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].scope[0] == '#') add_region_internal(s_channels[i].scope + 1);
    }
    s_store_fs_init_done = true;
    __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
    ESP_LOGI(TAG, "Store FS init on storage_task: %d contacts, %d channels, identity='%s'",
             s_contact_count, s_channel_count, s_identity.name);
}

static void storage_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Storage task started on core %d", (int)xPortGetCoreID());

    while (1) {
        mc_storage_desc_t d;
        if (xQueueReceive(s_storage_queue, &d, portMAX_DELAY) != pdTRUE) continue;

        if (d.slot_index & MC_BATCH_DESC_FLAG) {
            int bidx = d.slot_index & 0x7FFF;
            if (!s_batch_pool || bidx >= MC_BATCH_POOL_SIZE) continue;
            mc_batch_slot_t *b = &s_batch_pool[bidx];
            xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
            if (b->generation != d.generation || b->state == MC_SLOT_FREE) {
                xSemaphoreGive(s_pool_mutex);
                continue;
            }
            if (b->state == MC_SLOT_ABANDONED_WAIT_DONE) {
                /* Окно уже отменено вызывающим (RX_ABORT) — работу не начинаем */
                b->state = MC_SLOT_FREE;
                xSemaphoreGive(s_pool_mutex);
                continue;
            }
            xSemaphoreGive(s_pool_mutex);

            if (!mc_sd_power_is_mounted()) {
                /* SD размонтирована: партию не коммитим, read_ptr/курсоры LP не двигаются (P4). */
                xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
                b->commit_bytes = 0;
                b->commit_items = 0;
                b->store_err = 1;
                xSemaphoreGive(s_pool_mutex);
                store_complete_batch(bidx);
                continue;
            }

            uint16_t cb = 0, ci = 0, se = 0;
            store_ingest_batch(bidx, b->data, b->data_len, &cb, &ci, &se, b->item_results, MC_BATCH_MAX_ITEMS);
            xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
            b->commit_bytes = cb;
            b->commit_items = ci;
            b->store_err = se;
            xSemaphoreGive(s_pool_mutex);
            store_complete_batch(bidx);
            continue;
        }

        int idx = d.slot_index;
        if (idx >= MC_STORE_POOL_SIZE) continue;
        xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
        uint8_t st = s_pool[idx].state;
        if (s_pool[idx].generation != d.generation || st == MC_SLOT_FREE) {
            xSemaphoreGive(s_pool_mutex);
            continue;
        }
        uint8_t cmd = s_pool[idx].cmd;
        if (st == MC_SLOT_ABANDONED_WAIT_DONE &&
            (cmd == MC_STORAGE_CMD_LOAD_MSGS || cmd == MC_STORAGE_CMD_LOAD_CHAT_PAGE)) {
            s_pool[idx].state = MC_SLOT_FREE;
            xSemaphoreGive(s_pool_mutex);
            continue;
        }
        xSemaphoreGive(s_pool_mutex);

        int res = 0;
        esp_err_t err = ESP_OK;
        if (cmd == MC_STORAGE_CMD_MOUNT_SD) {
            err = mc_sd_power_mount();
            if (err == ESP_OK) {
                mc_fs_latch_clear(fs_ctx());
                store_init_fs_on_store_task();
            } else {
                g_mc_diag.sd_last_err = (int32_t)err;
            }
            store_complete_common(idx, (err == ESP_OK) ? 0 : -1, err);
            continue;
        }
        if (cmd == MC_STORAGE_CMD_UNMOUNT_SD) {
            if (s_save_timer) esp_timer_stop(s_save_timer);
            s_save_pending = false;
            bool vo4_off = (s_pool[idx].lrs_arg != 0u);
            if (mc_sd_power_is_mounted()) {
                (void)flush_dirty_meta_now();
            }
            err = mc_sd_power_unmount_ex(vo4_off);
            res = (err == ESP_OK) ? 0 : -1;
            store_complete_common(idx, res, err);
            continue;
        }
        if (!mc_sd_power_is_mounted()) {
            /* Намеренно размонтированная SD (подготовка ко сну / unmount): файловые операции
             * не выполняем, store_error_latch ошибками отсутствующей ФС не отравляем. */
            if (cmd == MC_STORAGE_CMD_LOAD_MSGS || cmd == MC_STORAGE_CMD_LOAD_CHAT_PAGE ||
                cmd == MC_STORAGE_CMD_LOAD_BY_SEQ) {
                store_complete_load(idx, -1, ESP_ERR_INVALID_STATE);
            } else {
                store_complete_common(idx, -1, ESP_ERR_INVALID_STATE);
            }
            continue;
        }
        switch (cmd) {
        case MC_STORAGE_CMD_SAVE_CONTACTS:
            err = save_contacts_now();
            break;
        case MC_STORAGE_CMD_SAVE_CHANNELS:
            err = save_channels_now();
            break;
        case MC_STORAGE_CMD_SAVE_IDENTITY:
            save_identity_now();
            break;
        case MC_STORAGE_CMD_SAVE_DIRTY:
            err = save_dirty_now();
            break;
        case MC_STORAGE_CMD_FLUSH_ALL: {
            esp_err_t e1 = save_contacts_now();
            esp_err_t e2 = save_channels_now();
            save_identity_now();
            finish_evict_deleting(e1);
            bool dirty_left = s_meta_dirty_contacts || s_meta_dirty_channels;
            if (e1 != ESP_OK || e2 != ESP_OK || dirty_left || s_fs_ctx.store_error_latch == MC_FS_LATCH_DEGRADED_SD) {
                err = ESP_FAIL;
            } else {
                /* Все dirty-данные подтверждённо записаны, очередь до барьера пуста — снимаем transient latch */
                mc_fs_latch_clear(fs_ctx());
                err = ESP_OK;
            }
            break;
        }
        case MC_STORAGE_CMD_APPEND_OUTGOING: {
            uint32_t oseq = 0;
            uint64_t ouid = 0;
            err = store_append_outgoing_from_slot(idx, &oseq, &ouid);
            xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
            if (s_pool[idx].state == MC_SLOT_IN_USE) {
                s_pool[idx].out_seq = oseq;
                s_pool[idx].rec_uid = ouid;
            }
            xSemaphoreGive(s_pool_mutex);
            break;
        }
        case MC_STORAGE_CMD_INGEST_ONE: {
            uint8_t ptype = 0;
            mc_ingest_result_t r = store_ingest_from_slot(idx, &ptype);
            flush_dirty_meta_now();
            if (r == MC_INGEST_RETRY_STORAGE) {
                err = ESP_FAIL;
                res = -1;
            } else {
                err = ESP_OK;
                res = (r == MC_INGEST_OK && (ptype == MC_TYPE_TXT_MSG || ptype == MC_TYPE_GRP_TXT)) ? 1 : 0;
            }
            break;
        }
        case MC_STORAGE_CMD_LOAD_MSGS: {
            int mm = s_pool[idx].max_msgs;
            int off = s_pool[idx].offset;
            char lpath[MC_STORE_PATH_MAX];
            snprintf(lpath, sizeof(lpath), "%s", s_pool[idx].path);
            int n = load_msgs_offset_on_store(lpath, mm, off);
            if (n > 0) { char tmp_lm[MC_STORE_PATH_MAX]; tmp_lm[0]='\0'; if (s_pool[idx].contact_idx >= 0) { xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)); int c2 = s_pool[idx].contact_idx; if (c2 < s_contact_count) contact_msg_path(&s_contacts[c2], tmp_lm, sizeof(tmp_lm)); xSemaphoreGive(s_storage_mutex); } else { channel_msg_path((uint8_t)s_pool[idx].channel_slot, tmp_lm, sizeof(tmp_lm)); } fix_stale_pending_in_staging_on_store(n, tmp_lm); }
            store_complete_load(idx, n, (n > 0 || n == 0) ? ESP_OK : ESP_FAIL);
            continue;
        }
        case MC_STORAGE_CMD_LOAD_CHAT_PAGE: {
            int mm = s_pool[idx].max_msgs;
            uint32_t off_new = (uint32_t)s_pool[idx].offset;
            uint32_t exp_gen = s_pool[idx].expected_gen;
            char lpath[MC_STORE_PATH_MAX];
            snprintf(lpath, sizeof(lpath), "%s", s_pool[idx].path);
            uint32_t tot = 0;
            int nf = 0;
            /* is_dm по contact_idx в слоте (>=0 = контакт, -1 = канал) */
            bool is_dm_q = (s_pool[idx].contact_idx >= 0);
            int ci_q = s_pool[idx].contact_idx;
            uint8_t pk_copy[32];
            uint8_t pf_copy[6];
            memset(pk_copy, 0, sizeof(pk_copy));
            memset(pf_copy, 0, sizeof(pf_copy));
            if (is_dm_q && ci_q >= 0) {
                xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
                if (ci_q < s_contact_count) {
                    memcpy(pk_copy, s_contacts[ci_q].pub_key, 32);
                    memcpy(pf_copy, s_contacts[ci_q].pub_key_prefix, 6);
                }
                xSemaphoreGive(s_storage_mutex);
            }
            int n = load_chat_page_on_store(is_dm_q, is_dm_q ? pk_copy : NULL, is_dm_q ? pf_copy : NULL,
                                            (uint8_t)s_pool[idx].channel_slot, lpath, mm, off_new, exp_gen, &tot, &nf);
            (void)lpath;
            xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
            s_pool[idx].total_stored = tot;
            xSemaphoreGive(s_pool_mutex);
            if (n > 0) { int nf_fixed = fix_stale_pending_in_staging_on_store(n, lpath); (void)nf_fixed; }
            store_complete_load(idx, (n == -3) ? -3 : n, (n == -3) ? ESP_OK : ((n < 0) ? ESP_FAIL : ESP_OK));
            continue;
        }
        case MC_STORAGE_CMD_REMOVE_CHANNEL: {
            int rc = remove_channel_on_store((uint8_t)s_pool[idx].channel_slot);
            res = rc;
            err = (rc < 0) ? ESP_FAIL : ESP_OK;
            break;
        }
        case MC_STORAGE_CMD_MARK_READ: {
            bool is_dm_m = (s_pool[idx].is_dm != 0);
            uint8_t slot_m = (uint8_t)s_pool[idx].channel_slot;
            bool all_m = (s_pool[idx].mark_all != 0);
            uint32_t lrs_m = s_pool[idx].lrs_arg;
            uint8_t pk_m[32];
            memcpy(pk_m, s_pool[idx].pub_key, 32);
            err = mark_chat_read_on_store(is_dm_m, pk_m, slot_m, all_m, lrs_m);
            res = (err == ESP_OK) ? 0 : -1;
            break;
        }
        case MC_STORAGE_CMD_LOAD_BY_SEQ: {
            int seq_pos = load_by_seq_on_store((s_pool[idx].is_dm != 0), s_pool[idx].pub_key,
                                               (uint8_t)s_pool[idx].channel_slot, s_pool[idx].lrs_arg);
            if (seq_pos == 1) {
                int n_copy = copy_recs_to_msg_staging(1, 1);
                store_complete_load(idx, n_copy, ESP_OK);
            } else if (seq_pos == 0) {
                store_complete_load(idx, 0, ESP_OK);
            } else {
                store_complete_load(idx, -1, ESP_FAIL);
            }
            continue;
        }
        case MC_STORAGE_CMD_UPDATE_MSG_STATUS: {
            char upath[MC_STORE_PATH_MAX];
            int u_pos = find_chat_pos_and_path_on_store((s_pool[idx].is_dm != 0), s_pool[idx].pub_key, NULL,
                                                        (uint8_t)s_pool[idx].channel_slot, upath, sizeof(upath));
            int urc = (u_pos >= 0) ? update_msg_status_on_store(upath, s_pool[idx].rec_uid,
                                                                s_pool[idx].lrs_arg, s_pool[idx].status,
                                                                (int8_t)s_pool[idx].reason, &res)
                                   : MC_STORE_ERR_NOT_FOUND;
            err = (urc == MC_STORE_OK) ? ESP_OK : ((urc == MC_STORE_ERR_NOT_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL);
            break;
        }
        case MC_STORAGE_CMD_DELETE_FILE: {
            const char *p = s_pool[idx].path;
            if (mc_fs_remove_file(fs_ctx(), p) != 0) err = ESP_FAIL;
            break;
        }
        case MC_STORAGE_CMD_CLEAR_CHAT:
            err = store_clear_chat_inplace(idx);
            break;
        case MC_STORAGE_CMD_ADD_CONTACT: {
            esp_err_t e = ESP_OK;
            int ci = store_add_contact_from_slot(idx, &e);
            res = ci;
            err = e;
            break;
        }
        case MC_STORAGE_CMD_REMOVE_CONTACT: {
            bool nf = false;
            int ci = s_pool[idx].contact_idx;
            if (ci == -2) {
                uint8_t key[MC_STORE_PUB_KEY_LEN];
                memcpy(key, s_pool[idx].pub_key, sizeof(key));
                ci = -1;
                xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
                ci = find_contact_index_by_full_key_locked(key);
                xSemaphoreGive(s_storage_mutex);
            }
            if (ci >= 0) err = store_remove_contact_at(ci, &nf);
            else { nf = true; err = ESP_OK; }
            res = nf ? -1 : 0;
            break;
        }
        case MC_STORAGE_CMD_CLEAR_CONTACTS:
            err = store_clear_all_contacts();
            break;
        case MC_STORAGE_CMD_RESTORE_V1BAK:
            res = meshcore_storage_restore_all_from_v1bak();
            err = (res < 0) ? ESP_FAIL : ESP_OK;
            break;
        case MC_STORAGE_CMD_CLEAN_RETENTION:
            res = store_clean_retention_inplace((uint8_t)s_pool[idx].channel_slot, s_pool[idx].cutoff_ts);
            break;
        case MC_STORAGE_CMD_TEST_RELOAD:
#if CONFIG_MESHOK_MC_TEST_FAULTS
            {
                bool cv2 = false, chv2 = false;
                load_contacts_ex(&cv2);
                load_channels_ex(&chv2);
                s_meta_v2_format = cv2 || chv2;
                if (s_v2_cache) {
                    for (int si = 0; si < MC_V2_INDEX_CACHE_HARD_MAX; si++) s_v2_cache->slots[si].loaded = false;
                }
                recover_deleting_at_boot();
            }
            xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
            __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
            xSemaphoreGive(s_storage_mutex);
            acl_request_sync();
#endif
            break;
        default:
            err = ESP_ERR_INVALID_ARG;
            break;
        }

        store_complete_common(idx, res, err);
    }
}

static int remove_channel_on_store(uint8_t slot)
{
    char path[MC_STORE_PATH_MAX];
    path[0] = '\0';
    bool found = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) {
            channel_msg_path(slot, path, sizeof(path));
            if (i < s_channel_count - 1) {
                memmove(&s_channels[i], &s_channels[i + 1],
                        sizeof(mc_channel_t) * (size_t)(s_channel_count - i - 1));
            }
            s_channel_count--;
            memset(&s_channels[s_channel_count], 0, sizeof(mc_channel_t));
            s_meta_dirty_channels = true;
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);

    memset(&s_chaux[slot], 0, sizeof(s_chaux[slot]));
    s_chaux[slot].ex.next_seq = 1;
    s_chaux[slot].generation = ++s_boot_gen_counter;

    if (!found) {
        /* Канала нет — путь детерминирован слотом, осиротевший файл/метаданные приведём в согласие */
        channel_msg_path(slot, path, sizeof(path));
    }

    int brc = mc_fs_delete_begin(fs_ctx(), path);
    if (brc != MC_STORE_OK) {
        load_channels();
        return -1;
    }
    if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), path);
    esp_err_t err = save_channels_now();
    if (err == ESP_OK) {
        mc_fs_delete_finish(fs_ctx(), path, true);
        char v1bak[MC_STORE_PATH_MAX];
        if (mc_fs_path_suffix(path, ".v1bak", v1bak, sizeof(v1bak)) == 0) mc_fs_remove_file(fs_ctx(), v1bak);
    } else {
        mc_fs_delete_finish(fs_ctx(), path, false);
        load_channels();
        return -1;
    }
    return found ? 1 : 0;
}

static int do_clear_chat_on_store(bool is_contact, int contact_idx, uint8_t channel_slot)
{
    char path[MC_STORE_PATH_MAX];
    path[0] = '\0';
    mc_chat_aux_state_t *aux = NULL;
    uint32_t new_gen = 1;

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_contact) {
        if (contact_idx >= 0 && contact_idx < s_contact_count) {
            contact_msg_path(&s_contacts[contact_idx], path, sizeof(path));
            s_contacts[contact_idx].total_msgs = 0;
            s_contacts[contact_idx].unread_count = 0;
            s_contacts[contact_idx].last_read_msg_index = 0;
            s_meta_dirty_contacts = true;
        }
        if (contact_idx >= 0 && contact_idx < MC_STORE_MAX_CONTACTS) aux = &s_caux[contact_idx];
    } else {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == channel_slot) {
                channel_msg_path(channel_slot, path, sizeof(path));
                s_channels[i].total_msgs = 0;
                s_channels[i].unread_count = 0;
                s_channels[i].last_read_msg_index = 0;
                s_meta_dirty_channels = true;
                break;
            }
        }
        if (path[0] == '\0') channel_msg_path(channel_slot, path, sizeof(path));
        aux = &s_chaux[channel_slot];
    }
    xSemaphoreGive(s_storage_mutex);

    if (!path[0]) return MC_STORE_ERR_NOT_FOUND;

    int rc = MC_STORE_OK;
    if (mc_fs_chat_file_format(fs_ctx(), path) == MC_CHAT_FMT_V2 || (aux && aux->fmt_v2)) {
        uint32_t gen = 1;
        rc = mc_v2_clear_chat(s_v2_cache, fs_ctx(), path, &gen);
        new_gen = gen;
        if (aux) {
            memset(&aux->ex, 0, sizeof(aux->ex));
            aux->ex.next_seq = 1;
            aux->extra_valid = 1;
            aux->fmt_v2 = 1;
            aux->fmt_known = 1;
            aux->generation = gen;
        }
    } else {
        rc = mc_fs_write_file_atomic(fs_ctx(), path, NULL, 0, NULL, 0, 0);
        new_gen = ++s_boot_gen_counter;
        if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), path);
        if (aux) {
            memset(&aux->ex, 0, sizeof(aux->ex));
            aux->ex.next_seq = 1;
            aux->extra_valid = 1;
            aux->fmt_v2 = 0;
            aux->fmt_known = 1;
            aux->generation = new_gen;
        }
    }
    if (rc != MC_STORE_OK) return rc;
    esp_err_t se = is_contact ? save_contacts_now() : save_channels_now();
    (void)new_gen;
    return (se == ESP_OK) ? MC_STORE_OK : MC_STORE_ERR_IO;
}

static esp_err_t mark_chat_read_on_store(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                         bool all, uint32_t last_read_seq)
{
    char path[MC_STORE_PATH_MAX];
    int pos = find_chat_pos_and_path_on_store(is_dm, pub_key32, NULL, channel_slot, path, sizeof(path));
    if (pos < 0) return ESP_ERR_NOT_FOUND;
    mc_chat_aux_state_t *aux = is_dm ? &s_caux[pos] : &s_chaux[channel_slot];

    if (aux->fmt_v2 || mc_fs_chat_file_format(fs_ctx(), path) == MC_CHAT_FMT_V2) {
        aux->fmt_v2 = 1;
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, aux->ex.next_seq, aux->ex.last_read_seq, &idx) != MC_STORE_OK) {
            return ESP_FAIL;
        }
        uint32_t new_lrs = 0, new_unr = 0, mseq = 0;
        int rc = mc_v2_mark_read(s_v2_cache, fs_ctx(), path, all, last_read_seq, idx->next_seq, idx->last_read_seq,
                                 &new_lrs, &new_unr, &mseq);
        if (rc != MC_STORE_OK) return ESP_FAIL;
        aux->ex.last_read_seq = new_lrs;
        aux->ex.unread_count = new_unr;
        aux->ex.stored_count = idx->stored_count;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        if (is_dm && pos < s_contact_count) {
            s_contacts[pos].unread_count = (new_unr > 65535u) ? 65535u : (uint16_t)new_unr;
            s_contacts[pos].last_read_msg_index = (new_lrs > 0) ? (new_lrs - 1u) : 0u;
            s_meta_dirty_contacts = true;
        } else {
            for (int i = 0; i < s_channel_count; i++) {
                if (s_channels[i].index == channel_slot) {
                    s_channels[i].unread_count = (new_unr > 65535u) ? 65535u : (uint16_t)new_unr;
                    s_channels[i].last_read_msg_index = (new_lrs > 0) ? (new_lrs - 1u) : 0u;
                    s_meta_dirty_channels = true;
                    break;
                }
            }
        }
        xSemaphoreGive(s_storage_mutex);
        return is_dm ? save_contacts_now() : save_channels_now();
    }

    /* v1: точная прежняя семантика last_read_msg_index (совместимость с тестами этапов 1–2) */
    uint32_t lri_out = 0, unr_out = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_dm) {
        mc_contact_t *c = &s_contacts[pos];
        if (all || c->total_msgs == 0) {
            c->last_read_msg_index = c->total_msgs ? (uint32_t)(c->total_msgs - 1u) : 0u;
            c->unread_count = 0;
        } else {
            uint32_t max_index = (uint32_t)c->total_msgs - 1u;
            uint32_t cl = (last_read_seq > 0) ? (last_read_seq - 1u) : 0u;
            if (cl > max_index) cl = max_index;
            if (cl >= c->last_read_msg_index) {
                c->last_read_msg_index = cl;
                c->unread_count = (uint16_t)(max_index - cl);
            }
        }
        lri_out = c->last_read_msg_index; unr_out = c->unread_count;
        s_meta_dirty_contacts = true;
    } else {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index != channel_slot) continue;
            mc_channel_t *ch = &s_channels[i];
            if (all || ch->total_msgs == 0) {
                ch->last_read_msg_index = ch->total_msgs ? (uint32_t)(ch->total_msgs - 1u) : 0u;
                ch->unread_count = 0;
            } else {
                uint32_t max_index = (uint32_t)ch->total_msgs - 1u;
                uint32_t cl = (last_read_seq > 0) ? (last_read_seq - 1u) : 0u;
                if (cl > max_index) cl = max_index;
                if (cl >= ch->last_read_msg_index) {
                    ch->last_read_msg_index = cl;
                    ch->unread_count = (uint16_t)(max_index - cl);
                }
            }
            lri_out = ch->last_read_msg_index; unr_out = ch->unread_count;
            s_meta_dirty_channels = true;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    aux->ex.last_read_seq = (lri_out == 0 && unr_out != 0) ? 0u : (lri_out + 1u);
    aux->ex.unread_count = unr_out;
    return is_dm ? save_contacts_now() : save_channels_now();
}

static int load_by_seq_on_store(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot, uint32_t seq)
{
    if (seq == 0) return 0;
    char path[MC_STORE_PATH_MAX];
    int pos = find_chat_pos_and_path_on_store(is_dm, pub_key32, NULL, channel_slot, path, sizeof(path));
    if (pos < 0) return 0;

    if (mc_fs_chat_file_format(fs_ctx(), path) == MC_CHAT_FMT_V2) {
        mc_chat_index_t *idx = NULL;
        if (mc_v2_get_index(s_v2_cache, fs_ctx(), path, 0, 0, &idx) != MC_STORE_OK || !idx) return -1;
        int found_p = -1;
        for (uint32_t i = 0; i < idx->count; i++) {
            if (idx->entries[i].seq == seq) { found_p = (int)i; break; }
        }
        if (found_p < 0) return 0;
        uint32_t off_new = idx->count - 1u - (uint32_t)found_p;
        uint16_t cnt = 0;
        uint32_t tot = 0, gen = 0;
        int rc = mc_v2_read_page(s_v2_cache, fs_ctx(), path, off_new, 1, 0, 0, 0,
                                 s_page_recs, &cnt, &tot, &gen);
        if (rc != MC_STORE_OK) return -1;
        return (cnt == 1 && s_page_recs[0].seq == seq) ? 1 : 0;
    }

    uint16_t tot_u16 = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (is_dm) tot_u16 = s_contacts[pos].total_msgs;
    else tot_u16 = (pos < s_channel_count) ? s_channels[pos].total_msgs : 0;
    xSemaphoreGive(s_storage_mutex);
    if (seq > tot_u16 || tot_u16 == 0) return 0;
    uint32_t off_new = (uint32_t)tot_u16 - seq;
    int produced = 0;
    uint32_t tot = 0;
    if (mc_fs_v1_read_page(fs_ctx(), path, true, 0, off_new, 1, s_page_recs, &produced, &tot) != MC_STORE_OK) return -1;
    if (produced == 1 && s_page_recs[0].msg_index + 1u == seq) return 1;
    return 0;
}

static int update_msg_status_on_store(const char *path, uint64_t record_uid, uint32_t seq, uint8_t new_status, int8_t new_reason, int *out_seq)
{
    if (out_seq) *out_seq = 0;
    if (mc_fs_chat_file_format(fs_ctx(), path) != MC_CHAT_FMT_V2) return MC_STORE_ERR_NOT_FOUND;
    uint32_t got_seq = 0;
    int rc = mc_v2_update_status_ex(s_v2_cache, fs_ctx(), path, record_uid, seq, new_status, new_reason, &got_seq);
    if (out_seq) *out_seq = (int)got_seq;
    return rc;
}

static bool deleting_cb_in_meta(const char *chat_path, void *user)
{
    (void)user;
    for (int i = 0; i < s_contact_count; i++) {
        char p[MC_STORE_PATH_MAX];
        contact_msg_path(&s_contacts[i], p, sizeof(p));
        if (strcmp(p, chat_path) == 0) return true;
    }
    for (int i = 0; i < s_channel_count; i++) {
        char p[MC_STORE_PATH_MAX];
        channel_msg_path(s_channels[i].index, p, sizeof(p));
        if (strcmp(p, chat_path) == 0) return true;
    }
    return false;
}

static uint32_t recover_deleting_scan_subdir(const char *subdir, uint32_t *found_out)
{
    char dir_path[MC_STORE_PATH_MAX];
    int w = snprintf(dir_path, sizeof(dir_path), "%s/%s", MC_TEST_DIR_BASE, subdir);
    if (w <= 0 || (size_t)w >= sizeof(dir_path)) return 0;

    DIR *d = opendir(dir_path);
    if (!d) return 0;

    uint32_t checked = 0;
    const char suffix[] = ".deleting";
    const size_t suf_len = sizeof(suffix) - 1u;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        if (nlen <= suf_len || strcmp(name + nlen - suf_len, suffix) != 0) continue;

        char chat_path[MC_STORE_PATH_MAX];
        int cp = snprintf(chat_path, sizeof(chat_path), "%s/%s/%.*s",
                          MC_TEST_DIR_BASE, subdir, (int)(nlen - suf_len), name);
        if (cp <= 0 || (size_t)cp >= sizeof(chat_path)) continue;
        if (found_out) (*found_out)++;
        mc_fs_recover_deleting(fs_ctx(), chat_path, deleting_cb_in_meta, NULL);
        checked++;
    }
    closedir(d);
    return checked;
}

static void recover_deleting_at_boot(void)
{
    uint32_t t0 = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t found = 0;
    uint32_t checked = 0;
    checked += recover_deleting_scan_subdir("chat", &found);
    checked += recover_deleting_scan_subdir("chan", &found);
    uint32_t dt = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) - t0;
    if (s_fs_ctx.delete_restore_events > 0 || dt > 50 || found > 0) {
        ESP_LOGI(TAG, "Startup .deleting check: %lu ms, restored=%lu, found=%lu, checked=%lu",
                 (unsigned long)dt, (unsigned long)s_fs_ctx.delete_restore_events,
                 (unsigned long)found, (unsigned long)checked);
    }
}

static esp_err_t store_append_outgoing_ex_impl(bool is_dm, const uint8_t *pub_key32, const uint8_t *prefix6,
                                               uint8_t channel_slot, const char *text, uint8_t status,
                                               uint32_t timestamp, uint32_t request_id,
                                               uint32_t *out_seq, uint64_t *out_uid)
{
    char path[MC_STORE_PATH_MAX];
    int pos = -1;
    mc_chat_aux_state_t *aux = open_chat_aux_on_store(is_dm, pub_key32, prefix6, channel_slot,
                                                      path, sizeof(path), &pos);
    if (!aux || pos < 0) return ESP_ERR_NOT_FOUND;

    char text_buf[MC_STORE_MAX_MSG_TEXT];
    text_buf[0] = '\0';
    size_t raw_tlen = text ? strnlen(text, MC_STORE_MAX_MSG_TEXT - 1u) : 0u;
    size_t safe_tlen = text ? utf8_safe_prefix_len_n(text, raw_tlen) : 0u;
    if (safe_tlen > MC_STORE_MAX_MSG_TEXT - 1u) safe_tlen = MC_STORE_MAX_MSG_TEXT - 1u;
    if (safe_tlen > 0) memcpy(text_buf, text, safe_tlen);
    text_buf[safe_tlen] = '\0';

    chat_msg_fields_t f;
    memset(&f, 0, sizeof(f));
    f.timestamp = timestamp;
    f.is_outgoing = 1;
    f.status = status;
    f.snr = 0;
    f.text_len = (uint16_t)safe_tlen;
    memcpy(f.text, text_buf, safe_tlen);

    uint8_t mix_in[32 + MC_STORE_MAX_MSG_TEXT];
    memset(mix_in, 0, sizeof(mix_in));
    if (is_dm) {
        if (pub_key32) memcpy(mix_in, pub_key32, 32);
        else if (prefix6) memcpy(mix_in, prefix6, 6);
    } else {
        mix_in[0] = channel_slot;
    }
    memcpy(mix_in + 32, text_buf, safe_tlen);
    memcpy(f.sender_prefix, s_identity.pub_key_prefix, MC_STORE_PUBKEY_PREFIX_LEN);

    uint64_t ruid = record_uid_from_parts(mix_in, 32 + safe_tlen, (uint64_t)timestamp, true, request_id);
    f.record_uid = ruid;

    mc_message_t tmp_msg;
    bool dup = false;
    esp_err_t aerr = append_chat_msg_on_store(path, aux, is_dm, pos, channel_slot, &f, ruid, &tmp_msg, &dup);
    if (aerr != ESP_OK) return aerr;
    if (out_seq) *out_seq = tmp_msg.seq;
    if (out_uid) *out_uid = tmp_msg.record_uid;

    return is_dm ? save_contacts_now() : save_channels_now();
}

/* ---- Deferred save timer и барьер ---- */

static void save_timer_callback(void *arg)
{
    (void)arg;
    if (s_save_pending) {
        s_save_pending = false;
        queue_async_meta_nonblock(MC_STORAGE_CMD_SAVE_DIRTY);
    }
}

static void init_save_timer(void)
{
    if (s_save_timer) return;
    esp_timer_create_args_t timer_args = {
        .callback = save_timer_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "contacts_save_timer",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&timer_args, &s_save_timer);
}

static void schedule_save_contacts(bool urgent)
{
    if (!s_save_timer) return;
    s_meta_dirty_contacts = true;
    if (urgent) {
        esp_timer_stop(s_save_timer);
        queue_async_meta_nonblock(MC_STORAGE_CMD_SAVE_CONTACTS);
        s_save_pending = false;
        return;
    }
    s_save_pending = true;
    esp_timer_stop(s_save_timer);
    esp_timer_start_once(s_save_timer, 300000000ULL);
}

void meshcore_storage_save_now(void)
{
    if (!s_inited || !s_storage_queue) return;
    if (s_save_timer) esp_timer_stop(s_save_timer);
    s_save_pending = false;
    esp_err_t err = meshcore_storage_flush_barrier(CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (err != ESP_OK) ESP_LOGW(TAG, "storage_save_now FLUSH_BARRIER failed: %d", (int)err);
}

void meshcore_storage_save(void)
{
    meshcore_storage_save_now();
}

/* ---- ACL worker (mc_acl_task): снимки pub_key под коротким mutex, LP-вызовы вне mutex ---- */

typedef struct {
    int n;
    uint32_t gen;
} acl_keep_ud_t;

static bool acl_keep_chat_cb(void *ud, const uint8_t pub32[32])
{
    acl_keep_ud_t *k = (acl_keep_ud_t *)ud;
    /* Если список контактов изменился во время прохода — ничего не удаляем на старом снимке */
    if (__atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED) != k->gen) return true;
    for (int i = 0; i < k->n; i++) {
        if (s_acl_snap[i].type == MC_CONTACT_CHAT && s_acl_snap[i].usable &&
            memcmp(s_acl_snap[i].pub_key, pub32, MC_STORE_PUB_KEY_LEN) == 0) {
            return true;
        }
    }
    return false;
}

static bool acl_pass_once(void)
{
    uint32_t gen = 0;
    int n = 0;

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    n = s_contact_count;
    if (n > MC_STORE_MAX_CONTACTS) n = MC_STORE_MAX_CONTACTS;
    for (int i = 0; i < n; i++) {
        memcpy(s_acl_snap[i].pub_key, s_contacts[i].pub_key, MC_STORE_PUB_KEY_LEN);
        s_acl_snap[i].type = s_contacts[i].type;
        s_acl_snap[i].usable = contact_has_usable_pubkey(&s_contacts[i]) ? 1 : 0;
    }
    gen = __atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED);
    xSemaphoreGive(s_storage_mutex);

    /* Шаг 5.1: слот не привязан к позиции i в s_contacts — берём стабильный слот из аллокатора gateway.
     * Временные слоты early NEW_CONTACT в карте заняты и другому контакту не выдаются. */
    for (int i = 0; i < n; i++) {
        if (__atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED) != gen) {
            return false;
        }
        if (s_acl_snap[i].type == MC_CONTACT_CHAT && s_acl_snap[i].usable) {
            uint16_t slot = MC_ACL_MAX_CONTACTS;
            if (mc_lp_gw_acl_alloc_slot_for_pub(s_acl_snap[i].pub_key, false, &slot) != ESP_OK) {
                continue;
            }
            uint8_t secret[32], enc[32];
            ed25519_key_exchange(secret, s_acl_snap[i].pub_key, s_identity.prv_key);
            mc_aes128_encrypt(MC_MASTER_KEY, enc, secret, 32);
            memset(secret, 0, sizeof(secret));
            mc_lp_gw_acl_write_sync(slot, s_acl_snap[i].pub_key, enc, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);
            memset(enc, 0, sizeof(enc));
        }
    }

    acl_keep_ud_t kud = { .n = n, .gen = gen };
    mc_lp_gw_acl_prune_sync(acl_keep_chat_cb, &kud, CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);

    if (__atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED) != gen) {
        return false;
    }
    return true;
}

static bool acl_pass_serialized(void)
{
    if (!s_acl_pass_mutex) return acl_pass_once();
    if (xSemaphoreTake(s_acl_pass_mutex, ms_to_ticks_ceil(60000)) != pdTRUE) return false;
    bool ok = acl_pass_once();
    xSemaphoreGive(s_acl_pass_mutex);
    return ok;
}

static void mc_acl_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "ACL task started on core %d", (int)xPortGetCoreID());
    while (1) {
        xSemaphoreTake(s_acl_wake_sem, portMAX_DELAY);
        for (int iter = 0; iter < 32; iter++) {
            __atomic_store_n(&s_acl_dirty, false, __ATOMIC_RELAXED);
            if (acl_pass_serialized() && !__atomic_load_n(&s_acl_dirty, __ATOMIC_RELAXED)) break;
            if (!__atomic_load_n(&s_acl_dirty, __ATOMIC_RELAXED)) break;
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (__atomic_load_n(&s_acl_dirty, __ATOMIC_RELAXED)) {
            vTaskDelay(pdMS_TO_TICKS(50));
            xSemaphoreGive(s_acl_wake_sem);
        }
    }
}

void meshcore_storage_sync_acl_all(void)
{
    if (!s_inited || !s_storage_mutex) return;
    if (on_store_task()) { acl_request_sync(); return; }

    for (int attempt = 0; attempt < 8; attempt++) {
        if (acl_pass_serialized()) break;
    }
}

/* ---- Identity API ---- */

const mc_identity_t *meshcore_storage_get_identity(void)
{
    return &s_identity;
}

bool meshcore_storage_set_name_ram(const char *name)
{
    if (!name || !s_storage_mutex) return false;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(200)) != pdTRUE) return false;
    strncpy(s_identity.name, name, MC_STORE_MAX_NAME - 1);
    s_identity.name[MC_STORE_MAX_NAME - 1] = '\0';
    xSemaphoreGive(s_storage_mutex);
    return true;
}

void meshcore_storage_set_name(const char *name)
{
    if (!name) return;
    meshcore_storage_set_name_ram(name);
    if (on_store_task()) save_identity_now();
    else {
        uint16_t gen = 0;
        int idx = common_slot_acquire(MC_STORAGE_CMD_SAVE_IDENTITY, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
        if (idx >= 0) common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
    }
}

void meshcore_storage_sign(uint8_t *sig64, const uint8_t *message, size_t msg_len)
{
    ed25519_sign(sig64, message, msg_len, s_identity.pub_key, s_identity.prv_key);
}

void meshcore_storage_shared_secret(uint8_t *secret32, const uint8_t *other_pub_key32)
{
    ed25519_key_exchange(secret32, other_pub_key32, s_identity.prv_key);
}

void meshcore_storage_encrypt_master_secret(uint8_t *enc_secret32, const uint8_t *secret32)
{
    mc_aes128_encrypt(MC_MASTER_KEY, enc_secret32, secret32, 32);
}


/* ---- MeshCore AES-128-ECB + HMAC-SHA256 decryption ---- */

/*
 * AES-128-ECB decrypt: decrypt src (multiple of 16 bytes) → dest.
 * key is MC_CIPHER_KEY_SIZE (16) bytes.
 * Returns number of decrypted bytes (= src_len, always multiple of 16).
 */
static int mc_aes128_decrypt(const uint8_t *key, uint8_t *dest,
                              const uint8_t *src, int src_len)
{
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_dec(&aes, key, 128);

    int done = 0;
    while (done < src_len) {
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_DECRYPT,
                               src + done, dest + done);
        done += 16;
    }
    mbedtls_aes_free(&aes);
    return done;
}

/*
 * HMAC-SHA256 using mbedtls_sha256 directly (mbedtls_md HMAC is unavailable).
 * Mirrors RFC 2104: HMAC(K, m) = H((K' ⊕ opad) || H((K' ⊕ ipad) || m))
 */
static void hmac_sha256(const uint8_t *key, uint8_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out[32])
{
    uint8_t k_ipad[64], k_opad[64];
    uint8_t inner_hash[32];

    /* If key > 64 bytes, hash it first */
    uint8_t actual_key[32];
    if (key_len > 64) {
        mbedtls_sha256(key, key_len, actual_key, 0);
        key = actual_key;
        key_len = 32;
    }

    /* Prepare padded key XOR ipad/opad */
    memset(k_ipad, 0x36, 64);
    memset(k_opad, 0x5c, 64);
    for (int i = 0; i < key_len; i++) {
        k_ipad[i] ^= key[i];
        k_opad[i] ^= key[i];
    }

    /* Inner hash: H(k_ipad || msg) */
    uint8_t work_buf[64 + 256];
    memcpy(work_buf, k_ipad, 64);
    memcpy(work_buf + 64, msg, msg_len);
    mbedtls_sha256(work_buf, 64 + msg_len, inner_hash, 0);

    /* Outer hash: H(k_opad || inner_hash) — reuse work_buf */
    memcpy(work_buf, k_opad, 64);
    memcpy(work_buf + 64, inner_hash, 32);
    mbedtls_sha256(work_buf, 64 + 32, out, 0);
}

/*
 * Verify HMAC-SHA256 MAC, then AES-128-ECB decrypt.
 *
 * src layout: [HMAC:2][ciphertext:N*16]
 * secret: 32-byte PSK array (first 16 = AES key, full 32 = HMAC key).
 *         For 16-byte PSKs the remaining 16 bytes must be zero (matches
 *         MeshCoreLarson behaviour which always uses PUB_KEY_SIZE=32).
 *
 * Returns decrypted length (>0) on success, 0 on HMAC mismatch or error.
 */
static int mc_mac_then_decrypt(const uint8_t *secret,
                                uint8_t *dest, const uint8_t *src, int src_len)
{
    if (src_len <= MC_CIPHER_MAC_SIZE) return 0;

    const uint8_t *ciphertext = src + MC_CIPHER_MAC_SIZE;
    int cipher_len = src_len - MC_CIPHER_MAC_SIZE;
    if (cipher_len % 16 != 0 || cipher_len <= 0) return 0;

    /* Compute HMAC-SHA256 over ciphertext, truncated to MC_CIPHER_MAC_SIZE. */
    uint8_t hmac_full[32];
    hmac_sha256(secret, MC_PUB_KEY_SIZE, ciphertext, (size_t)cipher_len, hmac_full);

    /* Compare first MC_CIPHER_MAC_SIZE bytes of HMAC with received MAC */
    if (memcmp(hmac_full, src, MC_CIPHER_MAC_SIZE) != 0) {
        ESP_LOGD(TAG, "HMAC mismatch (expected %02x%02x, got %02x%02x)",
                 hmac_full[0], hmac_full[1], src[0], src[1]);
        return 0;
    }

    /* Decrypt — AES key = first MC_CIPHER_KEY_SIZE bytes of secret */
    return mc_aes128_decrypt(secret, dest, ciphertext, cipher_len);
}

/*
 * AES-128-ECB encrypt: mirrors MeshCore Utils::encrypt.
 * Last partial block is zero-padded to 16 bytes.
 * Returns encrypted length (multiple of 16).
 */
static int mc_aes128_encrypt(const uint8_t *key, uint8_t *dest,
                              const uint8_t *src, int src_len)
{
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);

    const uint8_t *sp = src;
    uint8_t *dp = dest;
    while (src_len >= 16) {
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, sp, dp);
        dp += 16; sp += 16; src_len -= 16;
    }
    if (src_len > 0) {
        uint8_t tmp[16];
        memset(tmp, 0, 16);
        memcpy(tmp, sp, src_len);
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, tmp, dp);
        dp += 16;
    }
    mbedtls_aes_free(&aes);
    return (int)(dp - dest);
}

/*
 * Encrypt plaintext then prepend 2-byte HMAC-SHA256 MAC.
 * Mirrors MeshCore Utils::encryptThenMAC.
 * dest layout: [HMAC:2][ciphertext...]
 * secret: 32 bytes (first 16 = AES key, full 32 = HMAC key).
 * Returns total written bytes (including MAC).
 */
static int mc_encrypt_then_mac(const uint8_t *secret32,
                                uint8_t *dest,
                                const uint8_t *src, int src_len)
{
    int enc_len = mc_aes128_encrypt(secret32, dest + MC_CIPHER_MAC_SIZE, src, src_len);

    uint8_t hmac_full[32];
    hmac_sha256(secret32, MC_PUB_KEY_SIZE, dest + MC_CIPHER_MAC_SIZE, (size_t)enc_len, hmac_full);

    memcpy(dest, hmac_full, MC_CIPHER_MAC_SIZE);
    return MC_CIPHER_MAC_SIZE + enc_len;
}

static bool scope_key_nonzero(const uint8_t key[16])
{
    uint8_t acc = 0;
    for (int i = 0; i < 16; i++) acc |= key[i];
    return acc != 0;
}

/* Mirrors MeshCore TransportKey::calcTransportCode(): HMAC-SHA256(key16, ptype || payload) */
static uint16_t mc_calc_transport_code(const uint8_t key[16], uint8_t ptype,
                                       const uint8_t *payload, uint8_t payload_len)
{
    uint8_t msg[1 + MC_MAX_PACKET_PAYLOAD];
    uint8_t hmac_full[32];
    if (payload_len > MC_MAX_PACKET_PAYLOAD) payload_len = MC_MAX_PACKET_PAYLOAD;
    msg[0] = ptype;
    memcpy(msg + 1, payload, payload_len);
    hmac_sha256(key, 16, msg, (size_t)(1 + payload_len), hmac_full);

    uint16_t code = (uint16_t)hmac_full[0] | ((uint16_t)hmac_full[1] << 8);
    if (code == 0) code++;
    else if (code == 0xFFFF) code--;
    return code;
}


/* Derive convenience fields from pub_key */
static void identity_update_derived(void)
{
    /* pub_key_prefix = first 6 bytes of Ed25519 public key */
    memcpy(s_identity.pub_key_prefix, s_identity.pub_key, MC_STORE_PUBKEY_PREFIX_LEN);
    /* identity_hash = first byte of pub_key (MeshCore PATH_HASH_SIZE = 1) */
    s_identity.identity_hash = s_identity.pub_key[0];
}

static void load_identity(void)
{
    memset(&s_identity, 0, sizeof(s_identity));
    strncpy(s_identity.name, "MeshCore-P4", MC_STORE_MAX_NAME - 1);

    nvs_handle_t h;
    bool have_keys = false;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = MC_STORE_MAX_NAME;
        nvs_get_str(h, "name", s_identity.name, &len);
        /* Try loading full Ed25519 keypair */
        size_t pub_len = MC_STORE_PUB_KEY_LEN;
        size_t prv_len = MC_STORE_PRV_KEY_LEN;
        esp_err_t err_pub = nvs_get_blob(h, "pub_key", s_identity.pub_key, &pub_len);
        esp_err_t err_prv = nvs_get_blob(h, "prv_key", s_identity.prv_key, &prv_len);
        if (err_pub == ESP_OK && pub_len == MC_STORE_PUB_KEY_LEN &&
            err_prv == ESP_OK && prv_len == MC_STORE_PRV_KEY_LEN) {
            have_keys = true;
        }
        /* Load auto-add mode */
        uint8_t aam = MC_AUTO_ADD_ALL;
        nvs_get_u8(h, "auto_add", &aam);
        s_auto_add_mode = aam;
        /* Load path hash size (MeshCore v1.11+) */
        uint8_t hs = 1;
        nvs_get_u8(h, "hash_size", &hs);
        if (hs < 1 || hs > 3) hs = 1;
        s_hash_size = hs;

        size_t scope_key_len = sizeof(s_scope_key);
        if (nvs_get_blob(h, "scope_key", s_scope_key, &scope_key_len) != ESP_OK ||
            scope_key_len != sizeof(s_scope_key)) {
            memset(s_scope_key, 0, sizeof(s_scope_key));
        }
        size_t scope_name_len = sizeof(s_scope_name) - 1;
        if (nvs_get_str(h, "scope_name", s_scope_name, &scope_name_len) != ESP_OK) {
            s_scope_name[0] = '\0';
        }
        s_scope_name[sizeof(s_scope_name) - 1] = '\0';

        s_known_region_count = 0;
        uint8_t reg_cnt = 0;
        if (nvs_get_u8(h, "reg_cnt", &reg_cnt) == ESP_OK && reg_cnt <= MC_MAX_KNOWN_REGIONS) {
            size_t reg_bytes = sizeof(s_known_regions);
            if (nvs_get_blob(h, "reg_list", s_known_regions, &reg_bytes) == ESP_OK &&
                reg_bytes == sizeof(s_known_regions)) {
                for (int i = 0; i < reg_cnt; i++) {
                    s_known_regions[i][MC_SCOPE_NAME_LEN - 1] = '\0';
                    if (s_known_regions[i][0] == '\0') break;
                    s_known_region_count++;
                }
            }
        }
        nvs_close(h);
    }
    if (s_scope_name[0] == '#') {
        add_region_internal(s_scope_name + 1);
    }
    meshcore_set_scope_key(s_scope_key);
    ESP_LOGI(TAG, "Path hash size: %u byte(s) (MeshCore default=1)", (unsigned)s_hash_size);

    if (!have_keys) {
        /* First boot: generate a proper Ed25519 keypair from a random seed */
        uint8_t seed[32];
        esp_fill_random(seed, sizeof(seed));
        /* ED25519_NO_SEED is defined; ed25519_create_keypair uses supplied seed */
        ed25519_create_keypair(s_identity.pub_key, s_identity.prv_key, seed);
        /* Wipe seed from RAM immediately */
        memset(seed, 0, sizeof(seed));
        save_identity_now();
        ESP_LOGI(TAG, "Generated new Ed25519 identity: pub[0]=%02X", s_identity.pub_key[0]);
    }

    identity_update_derived();
    ESP_LOGI(TAG, "Identity: name=%s hash=%02X prefix=%02X%02X%02X%02X%02X%02X",
             s_identity.name, s_identity.identity_hash,
             s_identity.pub_key_prefix[0], s_identity.pub_key_prefix[1],
             s_identity.pub_key_prefix[2], s_identity.pub_key_prefix[3],
             s_identity.pub_key_prefix[4], s_identity.pub_key_prefix[5]);
}

bool meshcore_storage_load_identity_only(void)
{
    /* Lightweight NVS-only identity load. Used at early wakeup
     * (WAKEUP_REASON_NEW_CONTACT) before meshcore_storage_init() has
     * run — so s_storage_mutex and the SD task don't exist yet. */
    memset(&s_identity, 0, sizeof(s_identity));
    strncpy(s_identity.name, "MeshCore-P4", MC_STORE_MAX_NAME - 1);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = MC_STORE_MAX_NAME;
    nvs_get_str(h, "name", s_identity.name, &len);

    size_t pub_len = MC_STORE_PUB_KEY_LEN;
    size_t prv_len = MC_STORE_PRV_KEY_LEN;
    esp_err_t err_pub = nvs_get_blob(h, "pub_key", s_identity.pub_key, &pub_len);
    esp_err_t err_prv = nvs_get_blob(h, "prv_key", s_identity.prv_key, &prv_len);
    nvs_close(h);

    if (err_pub != ESP_OK || pub_len != MC_STORE_PUB_KEY_LEN ||
        err_prv != ESP_OK || prv_len != MC_STORE_PRV_KEY_LEN) {
        /* No keys in NVS — caller must fall through to full init which
         * generates a fresh keypair and saves it. */
        return false;
    }

    identity_update_derived();
    ESP_LOGI(TAG, "Early-wakeup identity loaded: hash=%02X prefix=%02X%02X%02X%02X%02X%02X",
             s_identity.identity_hash,
             s_identity.pub_key_prefix[0], s_identity.pub_key_prefix[1],
             s_identity.pub_key_prefix[2], s_identity.pub_key_prefix[3],
             s_identity.pub_key_prefix[4], s_identity.pub_key_prefix[5]);
    return true;
}


/* ---- Packet parsing helpers ---- */

/*
 * Parse raw MeshCore wire packet to extract routing info.
 * Returns payload start offset, or -1 on error.
 *
 * MeshCore v1.11+ path encoding:
 *   path_len byte contains: bits [5:0]=count, bits [7:6]=size code
 *   path_bytes = count * size
 */
static int parse_raw_header(const uint8_t *raw, uint8_t len,
                             uint8_t *ptype, uint8_t *route, uint8_t *path_len_out,
                             bool *has_tc)
{
    if (len < 3) return -1;
    if (mc_get_payload_ver(raw[0]) > MC_PAYLOAD_VER_1) return -1;
    *ptype    = mc_get_payload_type(raw[0]);
    *route    = mc_get_route_type(raw[0]);
    *has_tc   = mc_has_transport_codes(raw[0]);

    int idx = 1;
    if (*has_tc) idx += 4;
    if (idx >= len) return -1;

    /* MeshCore v1.11+: path_len is encoded */
    uint8_t path_len_enc = raw[idx++];
    if (!mc_path_is_valid(path_len_enc)) return -1;

    *path_len_out = mc_path_get_byte_len(path_len_enc);  /* Return byte length */
    idx += *path_len_out;
    if (idx >= len) return -1;
    if (len - idx > MC_MAX_PACKET_PAYLOAD) return -1;
    return idx;
}



/* ---- Scope / regions ---- */

static bool add_region_internal(const char *bare_name)
{
    if (!bare_name || !bare_name[0]) return false;
    char regs[MC_MAX_KNOWN_REGIONS][MC_SCOPE_NAME_LEN];
    int new_cnt = 0;

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_known_region_count; i++) {
        if (strcmp(s_known_regions[i], bare_name) == 0) {
            xSemaphoreGive(s_storage_mutex);
            return false;
        }
    }
    if (s_known_region_count >= MC_MAX_KNOWN_REGIONS) {
        xSemaphoreGive(s_storage_mutex);
        return false;
    }
    snprintf(s_known_regions[s_known_region_count], MC_SCOPE_NAME_LEN, "%s", bare_name);
    new_cnt = ++s_known_region_count;
    memcpy(regs, s_known_regions, sizeof(regs));
    xSemaphoreGive(s_storage_mutex);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "reg_list", regs, sizeof(regs));
        nvs_set_u8(h, "reg_cnt", (uint8_t)new_cnt);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

static int normalize_scope_input(const char *input, bool allow_inherit,
                                 char *bare_out, size_t bare_size)
{
    if (!input) return allow_inherit ? -1 : 0;
    while (*input == ' ' || *input == '\t' || *input == '\r' || *input == '\n') input++;
    if (*input == '#') input++;

    char tmp[MC_SCOPE_NAME_LEN + 16];
    snprintf(tmp, sizeof(tmp), "%s", input);
    size_t len = strlen(tmp);
    while (len > 0 && (tmp[len - 1] == ' ' || tmp[len - 1] == '\t' ||
                       tmp[len - 1] == '\r' || tmp[len - 1] == '\n')) {
        tmp[--len] = '\0';
    }
    if (len == 0) return allow_inherit ? -1 : 0;
    if (strcmp(tmp, "*") == 0) return 0;
    if (len >= bare_size || len >= MC_SCOPE_NAME_LEN - 1) return -2;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)tmp[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '$';
        if (!ok) return -2;
    }
    memcpy(bare_out, tmp, len + 1);
    return 1;
}

static void save_flood_scope(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "scope_key", s_scope_key, sizeof(s_scope_key));
        nvs_set_str(h, "scope_name", s_scope_name);
        nvs_commit(h);
        nvs_close(h);
    }
}

uint8_t meshcore_storage_get_auto_add_mode(void) { return s_auto_add_mode; }

void meshcore_storage_set_auto_add_mode(uint8_t mode)
{
    if (mode > MC_AUTO_ADD_CHAT) mode = MC_AUTO_ADD_ALL;
    s_auto_add_mode = mode;
    meshcore_shared_t *shared = meshcore_get_shared();
    if (shared) shared->config_auto_add_mode = mode;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "auto_add", s_auto_add_mode);
        nvs_commit(h);
        nvs_close(h);
    }
}

uint8_t meshcore_storage_get_hash_size(void) { return s_hash_size; }

void meshcore_storage_set_hash_size(uint8_t size)
{
    if (size < 1 || size > 3) size = 1;
    s_hash_size = size;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "hash_size", s_hash_size);
        nvs_commit(h);
        nvs_close(h);
    }
    meshcore_set_default_hash_size(s_hash_size);
}

void meshcore_storage_set_flood_scope_key(const uint8_t key[16])
{
    if (key && scope_key_nonzero(key)) {
        memcpy(s_scope_key, key, 16);
        s_scope_name[0] = '\0';
    } else {
        memset(s_scope_key, 0, sizeof(s_scope_key));
        s_scope_name[0] = '\0';
    }
    meshcore_set_scope_key(s_scope_key);
    save_flood_scope();
}

void meshcore_storage_set_flood_scope_name(const char *name)
{
    char bare[MC_SCOPE_NAME_LEN] = {0};
    int kind = normalize_scope_input(name, false, bare, sizeof(bare));
    if (kind == 1 && meshcore_scope_key_from_name(bare, s_scope_key)) {
        snprintf(s_scope_name, sizeof(s_scope_name), "#%s", bare);
        add_region_internal(bare);
    } else {
        memset(s_scope_key, 0, sizeof(s_scope_key));
        s_scope_name[0] = '\0';
    }
    meshcore_set_scope_key(s_scope_key);
    save_flood_scope();
}

void meshcore_storage_get_flood_scope_key(uint8_t out_key[16])
{
    if (out_key) memcpy(out_key, s_scope_key, 16);
}

const char *meshcore_storage_get_flood_scope_name(void) { return s_scope_name; }

bool meshcore_storage_flood_scope_active(void) { return scope_key_nonzero(s_scope_key); }

bool meshcore_scope_key_from_name(const char *name, uint8_t out_key[16])
{
    if (!name || !out_key) return false;
    char bare[MC_SCOPE_NAME_LEN];
    if (normalize_scope_input(name, false, bare, sizeof(bare)) != 1) return false;

    char hashtag[MC_SCOPE_NAME_LEN + 1];
    int n = snprintf(hashtag, sizeof(hashtag), "#%s", bare);
    uint8_t sha[32];
    mbedtls_sha256((const uint8_t *)hashtag, (size_t)n, sha, 0);
    memcpy(out_key, sha, 16);
    return scope_key_nonzero(out_key);
}

bool meshcore_storage_resolve_channel_scope_key(const mc_channel_t *ch, uint8_t out_key[16])
{
    if (ch && ch->scope[0] == '*') return false;
    if (ch && ch->scope[0] == '#' && meshcore_scope_key_from_name(ch->scope, out_key)) return true;
    if (scope_key_nonzero(s_scope_key)) {
        if (out_key) memcpy(out_key, s_scope_key, 16);
        return true;
    }
    return false;
}

int meshcore_storage_get_region_count(void) { return s_known_region_count; }

const char *meshcore_storage_get_region(int index)
{
    if (index < 0 || index >= s_known_region_count) return NULL;
    return s_known_regions[index];
}

bool meshcore_storage_add_region(const char *name)
{
    char bare[MC_SCOPE_NAME_LEN];
    if (normalize_scope_input(name, false, bare, sizeof(bare)) != 1) return false;
    return add_region_internal(bare);
}

bool meshcore_storage_remove_region(int index)
{
    if (index < 0 || index >= s_known_region_count) return false;
    char regs[MC_MAX_KNOWN_REGIONS][MC_SCOPE_NAME_LEN];
    uint8_t reg_cnt = 0;

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    memmove(s_known_regions[index], s_known_regions[index + 1],
            (size_t)(s_known_region_count - index - 1) * sizeof(s_known_regions[0]));
    s_known_region_count--;
    memset(s_known_regions[s_known_region_count], 0, sizeof(s_known_regions[0]));
    reg_cnt = (uint8_t)s_known_region_count;
    memcpy(regs, s_known_regions, sizeof(regs));
    xSemaphoreGive(s_storage_mutex);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "reg_list", regs, sizeof(regs));
        nvs_set_u8(h, "reg_cnt", reg_cnt);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

static void request_save_channels_sync(void)
{
    if (on_store_task()) {
        save_channels_now();
        return;
    }
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_SAVE_CHANNELS, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx >= 0) common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
}

static bool set_channel_scope_ram_impl(uint8_t slot, const char *name)
{
    char bare[MC_SCOPE_NAME_LEN] = {0};
    char new_scope[MC_SCOPE_NAME_LEN] = {0};
    int kind = normalize_scope_input(name, true, bare, sizeof(bare));
    if (kind == -2) {
        ESP_LOGW(TAG, "Invalid region scope name: '%s'", name ? name : "(null)");
        return false;
    }
    if (kind == 0) snprintf(new_scope, sizeof(new_scope), "*");
    else if (kind == 1) {
        snprintf(new_scope, sizeof(new_scope), "#%s", bare);
        add_region_internal(bare);
    } else {
        new_scope[0] = '\0';
    }

    bool found = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) {
            memcpy(s_channels[i].scope, new_scope, sizeof(s_channels[i].scope));
            s_meta_dirty_channels = true;
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);

    if (found) {
        ESP_LOGI(TAG, "Channel slot %u scope set to '%s'", (unsigned)slot, new_scope[0] ? new_scope : "(default)");
    }
    return found;
}

bool meshcore_storage_set_channel_scope_ram(uint8_t slot, const char *name)
{
    return set_channel_scope_ram_impl(slot, name);
}

void meshcore_storage_set_channel_scope(uint8_t slot, const char *name)
{
    if (set_channel_scope_ram_impl(slot, name)) request_save_channels_sync();
}

static bool set_channel_retention_ram_impl(uint8_t slot, uint32_t retention_sec)
{
    bool found = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) {
            s_channels[i].retention_sec = retention_sec;
            s_meta_dirty_channels = true;
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    return found;
}

bool meshcore_storage_set_channel_retention_ram(uint8_t slot, uint32_t retention_sec)
{
    return set_channel_retention_ram_impl(slot, retention_sec);
}

void meshcore_storage_set_channel_retention(uint8_t slot, uint32_t retention_sec)
{
    if (set_channel_retention_ram_impl(slot, retention_sec)) {
        request_save_channels_sync();
    }
}

uint32_t meshcore_storage_get_channel_retention(uint8_t slot)
{
    uint32_t ret = 0;
    if (!s_storage_mutex) return 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) { ret = s_channels[i].retention_sec; break; }
    }
    xSemaphoreGive(s_storage_mutex);
    return ret;
}

void meshcore_storage_wait_retention_idle(uint32_t timeout_ms)
{
    uint64_t deadline = (uint64_t)esp_timer_get_time() + (uint64_t)timeout_ms * 1000ULL;
    while (s_retention_busy && (uint64_t)esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---- Contacts ---- */

int meshcore_storage_get_contact_count(void) { return s_contact_count; }

const mc_contact_t *meshcore_storage_get_contact(int index)
{
    if (index < 0 || index >= s_contact_count) return NULL;
    return &s_contacts[index];
}

bool meshcore_storage_copy_contact(int index, mc_contact_t *out)
{
    if (!out || !s_storage_mutex) return false;
    bool ok = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (index >= 0 && index < s_contact_count) {
        memcpy(out, &s_contacts[index], sizeof(mc_contact_t));
        ok = true;
    }
    xSemaphoreGive(s_storage_mutex);
    return ok;
}

bool meshcore_storage_copy_channel(int index, mc_channel_t *out)
{
    if (!out || !s_storage_mutex) return false;
    bool ok = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (index >= 0 && index < s_channel_count) {
        memcpy(out, &s_channels[index], sizeof(mc_channel_t));
        ok = true;
    }
    xSemaphoreGive(s_storage_mutex);
    return ok;
}

bool meshcore_storage_contact_is_favorite(int index)
{
    if (index < 0 || index >= s_contact_count) return false;
    return (s_contacts[index].flags & MC_CONTACT_FLAG_FAVORITE) != 0;
}

void meshcore_storage_set_contact_favorite(int index, bool favorite)
{
    bool changed = false;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (index >= 0 && index < s_contact_count) {
        mc_contact_t *c = &s_contacts[index];
        uint8_t nf = favorite ? (uint8_t)(c->flags | MC_CONTACT_FLAG_FAVORITE)
                              : (uint8_t)(c->flags & (uint8_t)~MC_CONTACT_FLAG_FAVORITE);
        if (nf != c->flags) {
            c->flags = nf;
            s_meta_dirty_contacts = true;
            changed = true;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    if (changed) schedule_save_contacts(false);
}

int meshcore_storage_find_contact(const uint8_t *prefix6)
{
    if (!s_storage_mutex || !prefix6) return -1;
    int found = -1;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pub_key_prefix, prefix6, MC_STORE_PUBKEY_PREFIX_LEN) == 0) {
            found = i;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    return found;
}

static int find_contact_index_by_prefix_locked(const uint8_t *prefix6)
{
    if (!prefix6) return -1;
    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pub_key_prefix, prefix6, MC_STORE_PUBKEY_PREFIX_LEN) == 0) return i;
    }
    return -1;
}

static int find_contact_index_by_full_key_locked(const uint8_t *pub_key32)
{
    if (!pub_key32) return -1;
    for (int i = 0; i < s_contact_count; i++) {
        if (memcmp(s_contacts[i].pub_key, pub_key32, MC_STORE_PUB_KEY_LEN) == 0) return i;
    }
    return -1;
}

/* Только на storage_task (RAM + вытеснение файла вне mutex, счётчики под mutex, LP не вызывает). */
static int add_contact_inplace_on_store(const uint8_t *pub_key32, const char *name,
                                        uint8_t type, int8_t path_length, int8_t snr,
                                        bool *out_is_new)
{
    if (out_is_new) *out_is_new = false;
    if (!pub_key32) return -1;
    if (on_store_task()) {
        /* единый владелец */
    }

    char evict_path[MC_STORE_PATH_MAX];
    evict_path[0] = '\0';
    int result_idx = -1;
    uint32_t now_ts = meshcore_timestamp();

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    int idx = find_contact_index_by_prefix_locked(pub_key32);
    if (idx >= 0) {
        mc_contact_t *c = &s_contacts[idx];
        memcpy(c->pub_key, pub_key32, MC_STORE_PUB_KEY_LEN);
        if (name && name[0]) {
            strncpy(c->name, name, MC_STORE_MAX_NAME - 1);
            c->name[MC_STORE_MAX_NAME - 1] = '\0';
        }
        c->type = type;
        c->path_length = path_length;
        c->last_snr = snr;
        c->last_seen = now_ts;
        s_meta_dirty_contacts = true;
        __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
        result_idx = idx;
    } else {
        if (s_contact_count >= MC_STORE_MAX_CONTACTS) {
            int evict_idx = -1;
            uint32_t oldest = UINT32_MAX;
            for (int i = 0; i < s_contact_count; i++) {
                if (s_contacts[i].flags & MC_CONTACT_FLAG_FAVORITE) continue;
                if (s_contacts[i].last_seen < oldest) { oldest = s_contacts[i].last_seen; evict_idx = i; }
            }
            if (evict_idx >= 0) {
                contact_msg_path(&s_contacts[evict_idx], evict_path, sizeof(evict_path));
                if (evict_idx < s_contact_count - 1) {
                    memmove(&s_contacts[evict_idx], &s_contacts[evict_idx + 1],
                            sizeof(mc_contact_t) * (size_t)(s_contact_count - evict_idx - 1));
                    if (s_caux) memmove(&s_caux[evict_idx], &s_caux[evict_idx + 1],
                                        sizeof(mc_chat_aux_state_t) * (size_t)(s_contact_count - evict_idx - 1));
                }
                s_contact_count--;
            } else {
                ESP_LOGW(TAG, "Contact list full and all contacts are favorites");
            }
        }
        if (s_contact_count < MC_STORE_MAX_CONTACTS) {
            result_idx = s_contact_count++;
            mc_contact_t *c = &s_contacts[result_idx];
            memset(c, 0, sizeof(*c));
            memcpy(c->pub_key_prefix, pub_key32, MC_STORE_PUBKEY_PREFIX_LEN);
            memcpy(c->pub_key, pub_key32, MC_STORE_PUB_KEY_LEN);
            if (name && name[0]) {
                strncpy(c->name, name, MC_STORE_MAX_NAME - 1);
                c->name[MC_STORE_MAX_NAME - 1] = '\0';
            } else {
                char hex[16];
                prefix_to_hex(pub_key32, hex, sizeof(hex));
                snprintf(c->name, MC_STORE_MAX_NAME, "<%s>", hex);
            }
            c->type = type;
            c->flags = 0;
            c->path_length = path_length;
            c->last_snr = snr;
            c->last_seen = now_ts;
            if (s_caux) {
                memset(&s_caux[result_idx], 0, sizeof(mc_chat_aux_state_t));
                s_caux[result_idx].ex.next_seq = 1;
                s_caux[result_idx].generation = ++s_boot_gen_counter;
                s_caux[result_idx].extra_valid = 1;
            }
            s_meta_dirty_contacts = true;
            __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
            if (out_is_new) *out_is_new = true;
        }
    }
    xSemaphoreGive(s_storage_mutex);

    if (evict_path[0]) {
        /* Удаление данных вытесненного контакта — только через .deleting и завершение после сохранения meta */
        if (on_store_task()) {
            snprintf(s_last_evict_path, sizeof(s_last_evict_path), "%s", evict_path);
            if (mc_fs_delete_begin(fs_ctx(), evict_path) == MC_STORE_OK) {
                if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), evict_path);
            } else {
                s_last_evict_path[0] = '\0';
            }
            acl_request_sync();
        } else {
            /* Публичный путь всегда направляет add через storage_task; защитный вариант без прямой ФС здесь: */
            ESP_LOGW(TAG, "evict outside store_task: deferred via meta sync");
            acl_request_sync();
        }
    }
    acl_request_sync();
    return result_idx;
}

static int store_add_contact_from_slot(int slot_idx, esp_err_t *out_err)
{
    uint8_t pk[MC_STORE_PUB_KEY_LEN];
    char name[MC_STORE_MAX_NAME];
    memcpy(pk, s_pool[slot_idx].pub_key, sizeof(pk));
    memcpy(name, s_pool[slot_idx].name, sizeof(name));
    name[MC_STORE_MAX_NAME - 1] = '\0';
    uint8_t ctype = s_pool[slot_idx].contact_type;
    int8_t pl = s_pool[slot_idx].path_length;
    int8_t snr = s_pool[slot_idx].snr;

    int ci = add_contact_inplace_on_store(pk, name, ctype, pl, snr, NULL);
    esp_err_t e = (ci >= 0) ? save_contacts_now() : ESP_FAIL;
    finish_evict_deleting(e);
    if (out_err) *out_err = e;
    return ci;
}

int meshcore_storage_add_contact(const uint8_t *pub_key32, const char *name,
                                  uint8_t type, int8_t path_length, int8_t snr)
{
    if (!pub_key32 || !s_inited) return -1;
    if (on_store_task()) return add_contact_inplace_on_store(pub_key32, name, type, path_length, snr, NULL);

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_ADD_CONTACT, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return -1;
    memcpy(s_pool[idx].pub_key, pub_key32, sizeof(s_pool[idx].pub_key));
    if (name) snprintf(s_pool[idx].name, sizeof(s_pool[idx].name), "%s", name);
    s_pool[idx].contact_type = type;
    s_pool[idx].path_length = path_length;
    s_pool[idx].snr = snr;

    int ci = -1;
    esp_err_t err = common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, &ci);
    return (err == ESP_OK) ? ci : -1;
}

static void remove_contact_internal_locked(int index, char *path_buf, size_t path_sz)
{
    if (path_buf && path_sz) contact_msg_path(&s_contacts[index], path_buf, path_sz);
    if (index < s_contact_count - 1) {
        memmove(&s_contacts[index], &s_contacts[index + 1],
                sizeof(mc_contact_t) * (size_t)(s_contact_count - index - 1));
        if (s_caux) memmove(&s_caux[index], &s_caux[index + 1],
                            sizeof(mc_chat_aux_state_t) * (size_t)(s_contact_count - index - 1));
    }
    s_contact_count--;
    memset(&s_contacts[s_contact_count], 0, sizeof(mc_contact_t));
    if (s_caux) memset(&s_caux[s_contact_count], 0, sizeof(mc_chat_aux_state_t));
    s_meta_dirty_contacts = true;
    __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
}

static esp_err_t store_remove_contact_at(int contact_idx, bool *not_found)
{
    char path[MC_STORE_PATH_MAX];
    path[0] = '\0';
    if (not_found) *not_found = false;

    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (contact_idx < 0 || contact_idx >= s_contact_count) {
        xSemaphoreGive(s_storage_mutex);
        if (not_found) *not_found = true;
        return ESP_OK;
    }
    contact_msg_path(&s_contacts[contact_idx], path, sizeof(path));
    remove_contact_internal_locked(contact_idx, NULL, 0);
    xSemaphoreGive(s_storage_mutex);

    if (mc_fs_delete_begin(fs_ctx(), path) != MC_STORE_OK) {
        return ESP_FAIL;
    }
    if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), path);
    esp_err_t err = save_contacts_now();
    if (err == ESP_OK) {
        mc_fs_delete_finish(fs_ctx(), path, true);
        char v1bak[MC_STORE_PATH_MAX];
        if (mc_fs_path_suffix(path, ".v1bak", v1bak, sizeof(v1bak)) == 0) mc_fs_remove_file(fs_ctx(), v1bak);
    } else {
        mc_fs_delete_finish(fs_ctx(), path, false);
        load_contacts();
    }
    acl_request_sync();
    return err;
}

void meshcore_storage_remove_contact(int index)
{
    if (!s_inited || index < 0) return;
    if (on_store_task()) { store_remove_contact_at(index, NULL); return; }

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_REMOVE_CONTACT, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return;
    s_pool[idx].contact_idx = (int16_t)index;
    common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
}

static esp_err_t store_clear_all_contacts(void)
{
    int old_count = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    old_count = s_contact_count;
    if (old_count > MC_STORE_MAX_CONTACTS) old_count = MC_STORE_MAX_CONTACTS;
    if (old_count > 0) memcpy(s_contact_snap, s_contacts, (size_t)old_count * sizeof(mc_contact_t));
    memset(s_contacts, 0, sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS);
    if (s_caux) memset(s_caux, 0, sizeof(mc_chat_aux_state_t) * MC_STORE_MAX_CONTACTS);
    s_contact_count = 0;
    s_meta_dirty_contacts = true;
    __atomic_add_fetch(&s_contact_list_gen, 1u, __ATOMIC_RELAXED);
    xSemaphoreGive(s_storage_mutex);

    for (int i = 0; i < old_count; i++) {
        char path[MC_STORE_PATH_MAX];
        contact_msg_path(&s_contact_snap[i], path, sizeof(path));
        if (mc_fs_delete_begin(fs_ctx(), path) == MC_STORE_OK) {
            if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), path);
        }
    }
    esp_err_t err = save_contacts_now();
    for (int i = 0; i < old_count; i++) {
        char path[MC_STORE_PATH_MAX];
        contact_msg_path(&s_contact_snap[i], path, sizeof(path));
        mc_fs_delete_finish(fs_ctx(), path, err == ESP_OK);
    }
    if (err != ESP_OK) load_contacts();
    acl_request_sync();
    return err;
}

void meshcore_storage_clear_contacts(void)
{
    if (!s_inited) return;
    if (on_store_task()) { store_clear_all_contacts(); return; }
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_CLEAR_CONTACTS, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return;
    common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
    ESP_LOGI(TAG, "All contacts cleared");
}

/* ---- Channels ---- */

int meshcore_storage_get_channel_count(void) { return s_channel_count; }

const mc_channel_t *meshcore_storage_get_channel(int index)
{
    if (index < 0 || index >= s_channel_count) return NULL;
    return &s_channels[index];
}

static bool set_channel_ram_impl(uint8_t slot, const char *name, const uint8_t *psk, uint8_t psk_len)
{
    if (!psk || !name || !s_storage_mutex || slot >= MC_STORE_MAX_CHANNELS) return false;
    if (psk_len < 16) psk_len = 16;
    if (psk_len > 32) psk_len = 32;

    uint8_t sha_out[32];
    mbedtls_sha256(psk, psk_len, sha_out, 0);

    int idx = -1;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) { idx = i; break; }
    }
    bool existed = (idx >= 0);
    if (idx < 0 && s_channel_count < MC_STORE_MAX_CHANNELS) idx = s_channel_count++;
    if (idx >= 0) {
        uint32_t ret = existed ? s_channels[idx].retention_sec : 0;
        uint16_t tot = existed ? s_channels[idx].total_msgs : 0;
        uint16_t unr = existed ? s_channels[idx].unread_count : 0;
        uint32_t lrr = existed ? s_channels[idx].last_read_msg_index : 0;
        char scope[MC_SCOPE_NAME_LEN];
        if (existed) memcpy(scope, s_channels[idx].scope, sizeof(scope));
        else memset(scope, 0, sizeof(scope));

        mc_channel_t *ch = &s_channels[idx];
        memset(ch, 0, sizeof(*ch));
        ch->index = slot;
        strncpy(ch->name, name, MC_STORE_MAX_NAME - 1);
        ch->name[MC_STORE_MAX_NAME - 1] = '\0';
        memcpy(ch->psk, psk, psk_len);
        ch->psk_len = psk_len;
        ch->hash = sha_out[0];
        ch->total_msgs = tot;
        ch->unread_count = unr;
        ch->last_read_msg_index = lrr;
        memcpy(ch->scope, scope, sizeof(ch->scope));
        ch->retention_sec = ret;
        s_meta_dirty_channels = true;
    }
    xSemaphoreGive(s_storage_mutex);
    if (idx >= 0) {
        ESP_LOGI(TAG, "Channel[%d] '%s' hash=%02X", slot, name, sha_out[0]);
        return true;
    }
    return false;
}

bool meshcore_storage_set_channel_ram(uint8_t slot, const char *name, const uint8_t *psk, uint8_t psk_len)
{
    if (!set_channel_ram_impl(slot, name, psk, psk_len)) return false;
    meshcore_storage_sync_channel_hashes();
    return true;
}

void meshcore_storage_set_channel(uint8_t slot, const char *name,
                                   const uint8_t *psk, uint8_t psk_len)
{
    if (set_channel_ram_impl(slot, name, psk, psk_len)) {
        request_save_channels_sync();
        meshcore_storage_sync_channel_hashes();
    }
}

void meshcore_storage_remove_channel(uint8_t slot)
{
    if (!s_inited || !s_storage_mutex) return;
    if (on_store_task()) {
        remove_channel_on_store(slot);
        meshcore_storage_sync_channel_hashes();
        return;
    }
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_REMOVE_CHANNEL, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return;
    s_pool[idx].channel_slot = (int16_t)slot;
    common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
    meshcore_storage_sync_channel_hashes();
}

void meshcore_storage_sync_channel_hashes(void)
{
    uint8_t hashes[MC_STORE_MAX_CHANNELS];
    uint8_t count = 0;
    if (s_storage_mutex) xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count && count < MC_MAX_CHANNELS; i++) {
        hashes[count++] = s_channels[i].hash;
    }
    if (s_storage_mutex) xSemaphoreGive(s_storage_mutex);
    meshcore_set_channel_hashes(hashes, count);
}

/* ---- Messages ---- */

int meshcore_storage_get_contact_msg_count(int contact_idx)
{
    if (!s_storage_mutex || contact_idx < 0) return 0;
    int n = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (contact_idx < s_contact_count) n = s_contacts[contact_idx].total_msgs;
    xSemaphoreGive(s_storage_mutex);
    return n;
}

int meshcore_storage_get_channel_msg_count(uint8_t channel_slot)
{
    int n = 0;
    if (!s_storage_mutex) return 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == channel_slot) { n = s_channels[i].total_msgs; break; }
    }
    xSemaphoreGive(s_storage_mutex);
    return n;
}

void meshcore_storage_increment_contact_unread(int contact_idx)
{
    if (!s_storage_mutex || contact_idx < 0) return;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (contact_idx < s_contact_count) {
        if (s_contacts[contact_idx].unread_count != UINT16_MAX) s_contacts[contact_idx].unread_count++;
        s_meta_dirty_contacts = true;
    }
    xSemaphoreGive(s_storage_mutex);
}

void meshcore_storage_increment_channel_unread(uint8_t channel_slot)
{
    if (!s_storage_mutex) return;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == channel_slot) {
            if (s_channels[i].unread_count != UINT16_MAX) s_channels[i].unread_count++;
            s_meta_dirty_channels = true;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    queue_async_meta_nonblock(MC_STORAGE_CMD_SAVE_DIRTY);
}

int meshcore_storage_find_last_unread_msg_position(int contact_idx,
                                                    uint8_t channel_slot,
                                                    const mc_message_t *msgs,
                                                    int msg_count,
                                                    int base_offset)
{
    (void)base_offset;
    uint32_t last_read_idx = 0;
    uint32_t unread_count = 0;
    if (s_storage_mutex) xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (contact_idx >= 0) {
        if (contact_idx < s_contact_count) {
            last_read_idx = s_contacts[contact_idx].last_read_msg_index;
            unread_count = s_contacts[contact_idx].unread_count;
        }
    } else {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == channel_slot) {
                last_read_idx = s_channels[i].last_read_msg_index;
                unread_count = s_channels[i].unread_count;
                break;
            }
        }
    }
    if (s_storage_mutex) xSemaphoreGive(s_storage_mutex);

    if (unread_count == 0 || !msgs) return -1;
    uint32_t first_unread_idx = last_read_idx + 1;
    uint32_t last_unread_idx = last_read_idx + unread_count;
    int result = -1;
    for (int i = 0; i < msg_count; i++) {
        if (msgs[i].msg_index >= first_unread_idx && msgs[i].msg_index <= last_unread_idx) result = i;
    }
    return result;
}

static esp_err_t store_append_outgoing_from_slot(int slot_idx, uint32_t *out_seq, uint64_t *out_uid)
{
    uint8_t pk[MC_STORE_PUB_KEY_LEN];
    uint8_t pref[MC_STORE_PUBKEY_PREFIX_LEN];
    char text_buf[MC_STORE_MAX_MSG_TEXT];
    mc_store_slot_t *s = &s_pool[slot_idx];
    memcpy(pk, s->pub_key, sizeof(pk));
    memcpy(pref, s->pub_key_prefix, sizeof(pref));
    uint8_t tl = s->text_len;
    if (tl > MC_STORE_MAX_MSG_TEXT - 1) tl = MC_STORE_MAX_MSG_TEXT - 1;
    memcpy(text_buf, s->data, tl);
    text_buf[tl] = '\0';
    bool is_dm = s->is_dm != 0;
    bool has_pk = s->has_full_pub_key != 0;
    uint8_t chslot = (uint8_t)s->channel_slot;
    uint8_t status = s->status;
    uint32_t ts = s->timestamp;
    uint32_t req_id = s->request_id;
    uint32_t lseq = 0;
    uint64_t luid = 0;
    esp_err_t err = store_append_outgoing_ex_impl(is_dm, has_pk ? pk : NULL, pref, chslot, text_buf, status,
                                                  ts, req_id, &lseq, &luid);
    s->out_seq = lseq;
    s->rec_uid = luid;
    s->op_res.request_id = req_id;
    s->op_res.code = (err == ESP_OK) ? MC_STORE_OK : MC_STORE_ERR_IO;
    s->op_res.out_total = lseq;
    if (out_seq) *out_seq = lseq;
    if (out_uid) *out_uid = luid;
    return err;
}

static esp_err_t submit_append_outgoing_ex(bool is_dm, const uint8_t *pub_key32, const uint8_t *prefix6,
                                           uint8_t channel_slot, const char *text, uint8_t status,
                                           uint32_t timestamp, uint32_t request_id,
                                           uint32_t *out_seq, uint64_t *out_uid)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (out_seq) *out_seq = 0;
    if (out_uid) *out_uid = 0;

    char text_buf[MC_STORE_MAX_MSG_TEXT];
    text_buf[0] = '\0';
    size_t raw_tlen = text ? strnlen(text, MC_STORE_MAX_MSG_TEXT - 1u) : 0u;
    size_t safe_tlen = text ? utf8_safe_prefix_len_n(text, raw_tlen) : 0u;
    if (safe_tlen > MC_STORE_MAX_MSG_TEXT - 1u) safe_tlen = MC_STORE_MAX_MSG_TEXT - 1u;
    if (safe_tlen > 0) memcpy(text_buf, text, safe_tlen);
    text_buf[safe_tlen] = '\0';

    if (on_store_task()) {
        uint32_t lseq = 0;
        uint64_t luid = 0;
        esp_err_t e = store_append_outgoing_ex_impl(is_dm, pub_key32, prefix6, channel_slot, text_buf, status,
                                                    timestamp, request_id, &lseq, &luid);
        if (out_seq) *out_seq = lseq;
        if (out_uid) *out_uid = luid;
        return e;
    }

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_APPEND_OUTGOING, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    mc_store_slot_t *s = &s_pool[idx];
    s->is_dm = is_dm ? 1 : 0;
    if (pub_key32) {
        memcpy(s->pub_key, pub_key32, MC_STORE_PUB_KEY_LEN);
        s->has_full_pub_key = 1;
    }
    if (prefix6) memcpy(s->pub_key_prefix, prefix6, MC_STORE_PUBKEY_PREFIX_LEN);
    else if (pub_key32) memcpy(s->pub_key_prefix, pub_key32, MC_STORE_PUBKEY_PREFIX_LEN);
    s->channel_slot = (int16_t)channel_slot;
    s->status = status;
    s->timestamp = timestamp;
    s->request_id = request_id;
    s->text_len = (uint8_t)safe_tlen;
    if (safe_tlen > 0) memcpy(s->data, text_buf, safe_tlen);

    /* Синхронное ожидание слота с чтением out_seq/rec_uid до освобождения слота */
    mc_storage_desc_t d = { (uint16_t)idx, gen };
    if (xQueueSend(s_storage_queue, &d, ms_to_ticks_ceil(1000)) != pdTRUE) {
        common_slot_force_free(idx, gen);
        return ESP_ERR_TIMEOUT;
    }
    SemaphoreHandle_t sem = s_pool[idx].done_sem;
    uint32_t timeout_ms = CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
    bool got = (xSemaphoreTake(sem, ms_to_ticks_ceil(timeout_ms)) == pdTRUE);
    xSemaphoreTake(s_pool_mutex, ms_to_ticks_ceil(1000));
    if (!got && s_pool[idx].state == MC_SLOT_DONE) got = true;
    if (got) {
        esp_err_t err = s_pool[idx].err;
        uint32_t lseq = s_pool[idx].out_seq;
        uint64_t luid = s_pool[idx].rec_uid;
        xSemaphoreTake(s_pool[idx].done_sem, 0);
        s_pool[idx].state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        if (out_seq) *out_seq = lseq;
        if (out_uid) *out_uid = luid;
        return err;
    }
    if (s_pool[idx].state == MC_SLOT_IN_USE) s_pool[idx].state = MC_SLOT_ABANDONED_WAIT_DONE;
    xSemaphoreGive(s_pool_mutex);
    return ESP_ERR_TIMEOUT;
}

esp_err_t meshcore_storage_append_outgoing_contact_ex(const uint8_t *pub_key32, const uint8_t *dest_prefix6,
                                                      const char *text, uint8_t status, uint32_t timestamp,
                                                      uint32_t request_id, uint32_t *out_seq, uint64_t *out_uid)
{
    return submit_append_outgoing_ex(true, pub_key32, dest_prefix6, 0, text, status, timestamp, request_id,
                                     out_seq, out_uid);
}

esp_err_t meshcore_storage_append_outgoing_channel_ex(uint8_t channel_slot, const char *text, uint8_t status,
                                                      uint32_t timestamp, uint32_t request_id,
                                                      uint32_t *out_seq, uint64_t *out_uid)
{
    return submit_append_outgoing_ex(false, NULL, NULL, channel_slot, text, status, timestamp, request_id,
                                     out_seq, out_uid);
}

esp_err_t meshcore_storage_append_outgoing_contact(const uint8_t *dest_prefix6,
                                                   const char *text, uint8_t status,
                                                   uint32_t timestamp)
{
    return submit_append_outgoing_ex(true, NULL, dest_prefix6, 0, text, status, timestamp, 0, NULL, NULL);
}

esp_err_t meshcore_storage_append_outgoing_contact_key(const uint8_t *pub_key32,
                                                       const uint8_t *dest_prefix6,
                                                       const char *text, uint8_t status,
                                                       uint32_t timestamp)
{
    return submit_append_outgoing_ex(true, pub_key32, dest_prefix6, 0, text, status, timestamp, 0, NULL, NULL);
}

esp_err_t meshcore_storage_append_outgoing_channel(uint8_t channel_slot,
                                                   const char *text, uint8_t status,
                                                   uint32_t timestamp)
{
    return submit_append_outgoing_ex(false, NULL, NULL, channel_slot, text, status, timestamp, 0, NULL, NULL);
}

void meshcore_storage_mark_contact_read(int contact_idx)
{
    uint8_t pk[MC_STORE_PUB_KEY_LEN];
    if (!s_contacts || !s_storage_mutex) return;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (contact_idx < 0 || contact_idx >= s_contact_count) { xSemaphoreGive(s_storage_mutex); return; }
    memcpy(pk, s_contacts[contact_idx].pub_key, 32);
    xSemaphoreGive(s_storage_mutex);
    (void)meshcore_storage_mark_chat_read_key(true, pk, 0, true, 0, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
}

void meshcore_storage_mark_channel_read(uint8_t channel_slot)
{
    (void)meshcore_storage_mark_chat_read_key(false, NULL, channel_slot, true, 0, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
}

void meshcore_storage_set_contact_read_upto(int contact_idx, uint32_t last_read_msg_index)
{
    uint8_t pk[MC_STORE_PUB_KEY_LEN];
    if (!s_contacts || !s_storage_mutex) return;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (contact_idx < 0 || contact_idx >= s_contact_count) { xSemaphoreGive(s_storage_mutex); return; }
    memcpy(pk, s_contacts[contact_idx].pub_key, 32);
    xSemaphoreGive(s_storage_mutex);
    (void)meshcore_storage_mark_chat_read_key(true, pk, 0, false, last_read_msg_index + 1u,
                                              CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
}

void meshcore_storage_set_channel_read_upto(uint8_t channel_slot, uint32_t last_read_msg_index)
{
    (void)meshcore_storage_mark_chat_read_key(false, NULL, channel_slot, false, last_read_msg_index + 1u,
                                              CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
}

int meshcore_storage_total_unread(void)
{
    int total = 0;
    if (!s_storage_mutex) return 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_contact_count; i++) total += s_contacts[i].unread_count;
    for (int i = 0; i < s_channel_count; i++) total += s_channels[i].unread_count;
    xSemaphoreGive(s_storage_mutex);
    return total;
}

static esp_err_t store_clear_chat_inplace(int slot_idx)
{
    int ci = s_pool[slot_idx].contact_idx;
    int ch = s_pool[slot_idx].channel_slot;
    if (ci == -2) {
        uint8_t key[MC_STORE_PUB_KEY_LEN];
        memcpy(key, s_pool[slot_idx].pub_key, sizeof(key));
        ci = -1;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        ci = find_contact_index_by_full_key_locked(key);
        xSemaphoreGive(s_storage_mutex);
        if (ci < 0) return ESP_ERR_NOT_FOUND;
        return (do_clear_chat_on_store(true, ci, (uint8_t)ch) == MC_STORE_OK) ? ESP_OK : ESP_FAIL;
    }
    return (do_clear_chat_on_store(ci >= 0, ci, (uint8_t)ch) == MC_STORE_OK) ? ESP_OK : ESP_FAIL;
}

static void submit_clear_chat(bool is_contact, int contact_idx, uint8_t channel_slot)
{
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_CLEAR_CHAT, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return;
    s_pool[idx].contact_idx = is_contact ? (int16_t)contact_idx : (int16_t)-1;
    s_pool[idx].channel_slot = channel_slot;
    common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
}

void meshcore_storage_clear_contact_msgs(int contact_idx)
{
    if (!s_inited || contact_idx < 0) return;
    if (on_store_task()) { do_clear_chat_on_store(true, contact_idx, 0); return; }
    submit_clear_chat(true, contact_idx, 0);
}

void meshcore_storage_clear_channel_msgs(uint8_t channel_slot)
{
    if (!s_inited) return;
    if (on_store_task()) { do_clear_chat_on_store(false, -1, channel_slot); return; }
    submit_clear_chat(false, -1, channel_slot);
}

static int load_msgs_via_pool(bool is_contact, int contact_idx, uint8_t channel_slot,
                              mc_message_t *msgs, int max_msgs, int offset)
{
    if (!s_inited || !msgs || max_msgs <= 0 || !s_storage_mutex) return 0;
    if (max_msgs > MC_LOAD_STAGING_MAX) max_msgs = MC_LOAD_STAGING_MAX;
    if (offset < -1) offset = -1;

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_LOAD_MSGS, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return 0;

    char path[64] = {0};
    bool valid = true;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_contact) {
        if (contact_idx < 0 || contact_idx >= s_contact_count) valid = false;
        else contact_msg_path(&s_contacts[contact_idx], path, sizeof(path));
    } else {
        channel_msg_path(channel_slot, path, sizeof(path));
    }
    xSemaphoreGive(s_storage_mutex);

    if (!valid) {
        common_slot_force_free(idx, gen);
        return 0;
    }

    mc_store_slot_t *s = &s_pool[idx];
    snprintf(s->path, sizeof(s->path), "%s", path);
    s->contact_idx = (int16_t)(is_contact ? contact_idx : -1);
    s->channel_slot = (int16_t)channel_slot;
    s->max_msgs = (int16_t)max_msgs;
    s->offset = (int16_t)offset;
    s->out_msgs = msgs;

    int result = 0;
    esp_err_t err = common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, &result);
    return (err == ESP_OK) ? result : 0;
}

int meshcore_storage_load_contact_msgs(int contact_idx, mc_message_t *msgs, int max_msgs)
{
    return load_msgs_via_pool(true, contact_idx, 0, msgs, max_msgs, -1);
}

int meshcore_storage_load_channel_msgs(uint8_t channel_slot, mc_message_t *msgs, int max_msgs)
{
    return load_msgs_via_pool(false, -1, channel_slot, msgs, max_msgs, -1);
}

int meshcore_storage_load_contact_msgs_with_offset(int contact_idx, mc_message_t *msgs, int max_msgs, int offset)
{
    return load_msgs_via_pool(true, contact_idx, 0, msgs, max_msgs, offset);
}

int meshcore_storage_load_channel_msgs_with_offset(uint8_t channel_slot, mc_message_t *msgs, int max_msgs, int offset)
{
    return load_msgs_via_pool(false, -1, channel_slot, msgs, max_msgs, offset);
}

/* ---- Message Retention (только на storage_task) ---- */

static int store_clean_retention_inplace(uint8_t slot, uint32_t cutoff_ts)
{
    char path[MC_STORE_PATH_MAX];
    snprintf(path, sizeof(path), "%s/chan/%u.bin", MC_TEST_DIR_BASE, (unsigned)slot);

    if (mc_fs_chat_file_format(fs_ctx(), path) == MC_CHAT_FMT_V2 || s_chaux[slot].fmt_v2) {
        mc_chat_meta_extra_t mex;
        uint32_t removed = 0, gen = 0;
        uint32_t meta_next = s_chaux[slot].ex.next_seq;
        uint32_t meta_lrs = s_chaux[slot].ex.last_read_seq;
        int rc = mc_v2_retention_cutoff(s_v2_cache, fs_ctx(), path, cutoff_ts, meta_next, meta_lrs,
                                        &removed, &mex, &gen);
        if (rc != MC_STORE_OK) return 0;
        s_chaux[slot].ex = mex;
        s_chaux[slot].fmt_v2 = 1;
        s_chaux[slot].fmt_known = 1;
        s_chaux[slot].generation = gen;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == slot) {
                s_channels[i].total_msgs = (mex.stored_count > 65535u) ? 65535u : (uint16_t)mex.stored_count;
                s_channels[i].unread_count = (mex.unread_count > 65535u) ? 65535u : (uint16_t)mex.unread_count;
                break;
            }
        }
        xSemaphoreGive(s_storage_mutex);
        s_meta_dirty_channels = true;
        save_channels_now();
        if (removed > 0) ESP_LOGI(TAG, "Retention v2 slot %u: removed %lu msg(s), kept %lu",
                                  (unsigned)slot, (unsigned long)removed, (unsigned long)mex.stored_count);
        return (int)removed;
    }

    uint32_t lrs = s_chaux[slot].ex.last_read_seq;
    int kept = 0;
    uint32_t unread = 0;
    if (mc_fs_v1_retention_cutoff(fs_ctx(), path, cutoff_ts, lrs, &kept, &unread) != MC_STORE_OK) return 0;
    uint32_t old_tot = 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) { old_tot = s_channels[i].total_msgs; break; }
    }
    xSemaphoreGive(s_storage_mutex);
    if ((uint32_t)kept == old_tot) return 0;
    int removed = (old_tot > (uint32_t)kept) ? (int)(old_tot - (uint32_t)kept) : 0;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) {
            s_channels[i].total_msgs = (uint16_t)kept;
            s_channels[i].unread_count = (unread > 65535u) ? 65535u : (uint16_t)unread;
            break;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    s_chaux[slot].ex.stored_count = (uint32_t)kept;
    s_chaux[slot].ex.unread_count = unread;
    s_chaux[slot].ex.next_seq = (lrs > (uint32_t)kept ? lrs : (uint32_t)kept) + 1u;
    touch_chat_aux_invalidate(&s_chaux[slot]);
    s_meta_dirty_channels = true;
    save_channels_now();
    return removed;
}

/* ---- Raw packet processor (только на storage_task внутри store_ingest_*) ---- */

#define MC_ADVERT_MAX_APPDATA 32
#define ADVERT_PUBKEY_SIZE  32
#define ADVERT_TS_SIZE       4
#define ADVERT_SIG_SIZE     64
#define ADVERT_APPDATA_OFF  (ADVERT_PUBKEY_SIZE + ADVERT_TS_SIZE + ADVERT_SIG_SIZE)

static bool advert_signature_ok(const uint8_t *pub_key, const uint8_t *timestamp,
                                const uint8_t *signature,
                                const uint8_t *app_data, int app_data_len)
{
    uint8_t msg[32 + 4 + MC_ADVERT_MAX_APPDATA];
    int ml = 0;
    memcpy(&msg[ml], pub_key, 32); ml += 32;
    memcpy(&msg[ml], timestamp, 4); ml += 4;
    memcpy(&msg[ml], app_data, app_data_len); ml += app_data_len;
    return ed25519_verify(signature, msg, (size_t)ml, pub_key) == 1;
}

static void fill_hdr_path_from_raw(const uint8_t *raw, uint8_t raw_len, bool has_tc, mc_stored_msg_hdr_t *hdr)
{
    hdr->path_len_enc = 0;
    memset(hdr->path_bytes, 0, MC_MAX_PATH_SIZE);
    int path_start_off = 1 + (has_tc ? 4 : 0) + 1;
    if (path_start_off < 1 || path_start_off > raw_len) return;
    uint8_t penc = raw[path_start_off - 1];
    uint8_t plen = mc_path_get_byte_len(penc);
    if (plen > MC_MAX_PATH_SIZE) plen = MC_MAX_PATH_SIZE;
    hdr->path_len_enc = penc;
    if (plen > 0 && (path_start_off + plen) <= raw_len) {
        memcpy(hdr->path_bytes, &raw[path_start_off], plen);
    }
}

static void log_hp_ack_delegated(const uint8_t *raw, uint8_t raw_len, int dec_len,
                                uint8_t *dec_buf, const char *text_buf, uint8_t route,
                                uint8_t path_len, const uint8_t *sender_pk32)
{
    (void)dec_len;
    int ack_data_len = 5 + (int)strlen(text_buf);
    uint8_t sha_out[32];
    mbedtls_sha256_context c;
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, dec_buf, ack_data_len > 256 ? 256 : ack_data_len);
    mbedtls_sha256_update(&c, sender_pk32, MC_PUB_KEY_SIZE);
    mbedtls_sha256_finish(&c, sha_out);
    uint32_t ack_crc = 0;
    memcpy(&ack_crc, sha_out, 4);

    uint8_t ptype_route = (route == MC_ROUTE_DIRECT || route == MC_ROUTE_TRANSPORT_DIRECT)
                          ? MC_ROUTE_DIRECT : MC_ROUTE_FLOOD;
    int path_start = 1 + (mc_has_transport_codes(raw[0]) ? 4 : 0) + 1;
    uint8_t plenc = (path_start - 1 < raw_len) ? raw[path_start - 1] : 0;
    ESP_LOGI(TAG, "TXT_MSG: ACK delegated to LP-core crc=0x%08lx route=%s path_len_enc=0x%02x bytes=%d",
             (unsigned long)ack_crc, (ptype_route == MC_ROUTE_DIRECT) ? "DIRECT" : "FLOOD",
             (ptype_route == MC_ROUTE_DIRECT) ? plenc : 0, (int)path_len);
}

typedef struct {
    uint8_t pub_key[32];
    uint8_t prefix[MC_STORE_PUBKEY_PREFIX_LEN];
} dm_cand_t;
static dm_cand_t s_dm_cands[12];
static char s_dm_sender_name[MC_STORE_MAX_NAME];

static mc_ingest_result_t ingest_dispatch(const uint8_t *raw, uint8_t raw_len, int8_t snr,
                                          uint32_t recv_ts, uint64_t entry_ts64, uint8_t ptype, uint8_t route,
                                          uint8_t path_len, bool has_tc, int payload_off,
                                          uint8_t *out_ptype_for_rc)
{
    switch (ptype) {
    case MC_TYPE_TXT_MSG: {
        if (out_ptype_for_rc) *out_ptype_for_rc = ptype;
        uint8_t path_len_enc = raw[1 + (has_tc ? 4 : 0)];
        uint8_t preferred_hash_size = mc_path_get_hash_size(path_len_enc);
        if (preferred_hash_size < 1 || preferred_hash_size > 3) preferred_hash_size = 1;
        uint8_t hs_try[3] = { preferred_hash_size, 0, 0 };
        int hs_cnt = 1;
        for (uint8_t hs = 1; hs <= 3; hs++) if (hs != preferred_hash_size) hs_try[hs_cnt++] = hs;


        /* Проход по hash_size: снимок подходящих контактов для конкретного hash_size под короткий mutex */
        int sender_found = -1;
        uint8_t sender_pk[32], sender_prefix[6];
        memset(sender_pk, 0, sizeof(sender_pk));
        memset(sender_prefix, 0, sizeof(sender_prefix));
        int dec_len = 0;
        uint8_t *dec_buf = s_ingest_dec_buf;

        for (int hsi = 0; hsi < hs_cnt && sender_found < 0; hsi++) {
            uint8_t hash_size = hs_try[hsi];
            int poff = payload_off;
            if (poff >= raw_len) continue;

            const uint8_t *src_hash = &raw[poff + hash_size];
            const uint8_t *enc_data = &raw[poff + (2 * hash_size)];
            int enc_len = raw_len - poff - (2 * hash_size);
            if (poff + (int)(2 * hash_size) + MC_CIPHER_MAC_SIZE + 16 > raw_len) continue;

            int nc = 0;
            xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
            for (int i = 0; i < s_contact_count && nc < 12; i++) {
                if (!contact_has_usable_pubkey(&s_contacts[i])) continue;
                if (memcmp(s_contacts[i].pub_key, src_hash, hash_size) != 0) continue;
                memcpy(s_dm_cands[nc].pub_key, s_contacts[i].pub_key, 32);
                memcpy(s_dm_cands[nc].prefix, s_contacts[i].pub_key_prefix, MC_STORE_PUBKEY_PREFIX_LEN);
                nc++;
            }
            xSemaphoreGive(s_storage_mutex);

            for (int k = 0; k < nc; k++) {
                uint8_t shared[32];
                ed25519_key_exchange(shared, s_dm_cands[k].pub_key, s_identity.prv_key);
                int dl = mc_mac_then_decrypt(shared, dec_buf, enc_data, enc_len);
                memset(shared, 0, sizeof(shared));
                if (dl > 5) {
                    sender_found = k;
                    memcpy(sender_pk, s_dm_cands[k].pub_key, 32);
                    memcpy(sender_prefix, s_dm_cands[k].prefix, MC_STORE_PUBKEY_PREFIX_LEN);
                    dec_len = dl;
                    break;
                }
            }
        }
        if (sender_found < 0 || dec_len <= 5) {
            MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
            return MC_INGEST_SKIP;
        }

        uint8_t txt_flags = dec_buf[4] >> 2;
        if (txt_flags != 0) {
            MC_DIAG_INC(rx_skipped_other);
            return MC_INGEST_SKIP;
        }

        const char *tp = (const char *)&dec_buf[5];
        int text_len = dec_len - 5;
        while (text_len > 0 && tp[text_len - 1] == '\0') text_len--;
        if (text_len > MC_STORE_MAX_MSG_TEXT - 1) text_len = MC_STORE_MAX_MSG_TEXT - 1;
        if (text_len < 0) text_len = 0;
        text_len = (int)utf8_safe_prefix_len_n(tp, (size_t)text_len);

        char text_buf[MC_STORE_MAX_MSG_TEXT];
        memcpy(text_buf, tp, text_len);
        text_buf[text_len] = '\0';

        char path_buf[MC_STORE_PATH_MAX] = {0};
        char sender_name[MC_STORE_MAX_NAME] = {0};
        bool contact_alive = false;
        uint8_t sender_prefix6[6];
        memcpy(sender_prefix6, sender_prefix, 6);

        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        int ci_now = find_contact_index_by_full_key_locked(sender_pk);
        if (ci_now >= 0) {
            snprintf(sender_name, sizeof(sender_name), "%.*s", MC_STORE_MAX_NAME - 1, s_contacts[ci_now].name);
            contact_alive = true;
        }
        xSemaphoreGive(s_storage_mutex);
        if (!contact_alive) {
            MC_DIAG_INC(rx_skipped_other);
            return MC_INGEST_SKIP;
        }

        int pos_dm = -1;
        mc_chat_aux_state_t *aux = open_chat_aux_on_store(true, sender_pk, sender_prefix6, 0,
                                                          path_buf, sizeof(path_buf), &pos_dm);
        if (!aux || pos_dm < 0) {
            MC_DIAG_INC(storage_retry_events);
            return MC_INGEST_RETRY_STORAGE;
        }

        chat_msg_fields_t f;
        memset(&f, 0, sizeof(f));
        f.timestamp = recv_ts;
        f.record_uid = compute_incoming_uid_exact(raw, raw_len, entry_ts64);
        f.is_outgoing = 0;
        f.status = MC_MSG_STATUS_OK;
        f.snr = snr;
        /* path_bytes и path_len_enc из временного стекового заголовка */
        {
            mc_stored_msg_hdr_t ph;
            memset(&ph, 0, sizeof(ph));
            fill_hdr_path_from_raw(raw, raw_len, has_tc, &ph);
            f.path_len_enc = ph.path_len_enc;
            memcpy(f.path_bytes, ph.path_bytes, MC_MAX_PATH_SIZE);
        }
        memcpy(f.sender_prefix, sender_prefix6, 6);
        memcpy(f.text, text_buf, (size_t)text_len);
        f.text_len = (uint16_t)text_len;

        mc_message_t ui_msg;
        bool dup = false;
        uint64_t uid_before = f.record_uid;
        (void)uid_before;
        if (append_chat_msg_on_store(path_buf, aux, true, pos_dm, 0, &f, f.record_uid, &ui_msg, &dup) != ESP_OK) {
            g_mc_diag.sd_last_err = errno;
            return MC_INGEST_RETRY_STORAGE;
        }
        ui_msg.record_uid = (ui_msg.record_uid != 0) ? ui_msg.record_uid : f.record_uid;
        snprintf(ui_msg.sender_name, MC_STORE_MAX_NAME, "%.*s", MC_STORE_MAX_NAME - 1, sender_name);

        int ci_final = -1;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        ci_final = find_contact_index_by_full_key_locked(sender_pk);
        if (ci_final >= 0) {
            s_contacts[ci_final].last_seen = recv_ts;
            s_contacts[ci_final].last_snr = snr;
        }
        xSemaphoreGive(s_storage_mutex);

        if (dup) {
            /* Replay незакоммиченного окна LP: запись уже на SD и посчитана — отдаём OK для commit без повторного UI-события */
            ESP_LOGI(TAG, "TXT_MSG replay dedup by record_uid (seq=%lu) — commit without UI duplicate", (unsigned long)ui_msg.seq);
            return MC_INGEST_OK;
        }

        ESP_LOGI(TAG, "TXT_MSG from '%s': %.60s", sender_name, text_buf);
        MC_DIAG_INC(rx_stored);

        if (s_new_msg_callback && mc_ingest_should_notify_ui(MC_INGEST_OK) && ci_final >= 0) {
            s_new_msg_callback(false, ci_final, &ui_msg);
        }
        if (s_client_hook) {
            mc_store_event_info_t info;
            memset(&info, 0, sizeof(info));
            info.kind = MC_STORE_EV_NEW_MSG_DM;
            memcpy(info.pub_key, sender_pk, sizeof(info.pub_key));
            info.msg = ui_msg;
            s_client_hook(&info, s_client_hook_user_data);
        }

        log_hp_ack_delegated(raw, raw_len, dec_len, dec_buf, text_buf, route, path_len, sender_pk);
        return MC_INGEST_OK;
    }

    case MC_TYPE_GRP_TXT: {
        if (out_ptype_for_rc) *out_ptype_for_rc = ptype;
        int poff = payload_off;
        if (poff >= raw_len) {
            MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
            return MC_INGEST_SKIP;
        }
        uint8_t chan_hash = raw[poff];
        const uint8_t *enc_data = &raw[poff + 1];
        int enc_len = raw_len - poff - 1;
        uint8_t *dec_buf = s_ingest_dec_buf;
        int dec_len = 0;
        int chan_slot_id = -1;

        /* До 4 каналов с совпадающим хешем — снимок psk/slot под mutex, decrypt вне mutex */
        struct { uint8_t slot; uint8_t psk[32]; } ch_cands[4];
        int n_cand = 0;
        xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
        for (int i = 0; i < s_channel_count && n_cand < 4; i++) {
            if (s_channels[i].hash == chan_hash) {
                ch_cands[n_cand].slot = s_channels[i].index;
                memcpy(ch_cands[n_cand].psk, s_channels[i].psk, 32);
                n_cand++;
            }
        }
        xSemaphoreGive(s_storage_mutex);

        for (int i = 0; i < n_cand; i++) {
            int dl = mc_mac_then_decrypt(ch_cands[i].psk, dec_buf, enc_data, enc_len);
            if (dl > 0) {
                dec_len = dl;
                chan_slot_id = ch_cands[i].slot;
                break;
            }
        }
        if (chan_slot_id < 0 || dec_len <= 5) {
            MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
            ESP_LOGW(TAG, "GRP_TXT: decrypt failed (chan_hash=0x%02x, enc_len=%d, tried=%d)", chan_hash, enc_len, n_cand);
            return MC_INGEST_SKIP;
        }
        uint8_t txt_type = dec_buf[4];
        if ((txt_type >> 2) != 0) {
            MC_DIAG_INC(rx_skipped_other);
            return MC_INGEST_SKIP;
        }

        const char *text_ptr = (const char *)&dec_buf[5];
        int text_len = dec_len - 5;
        int actual_len = 0;
        while (actual_len < text_len && text_ptr[actual_len] != '\0') actual_len++;
        if (actual_len <= 0) {
            MC_DIAG_INC(rx_skipped_other);
            return MC_INGEST_SKIP;
        }
        if (actual_len > MC_STORE_MAX_MSG_TEXT - 1) actual_len = MC_STORE_MAX_MSG_TEXT - 1;
        actual_len = (int)utf8_safe_prefix_len_n(text_ptr, (size_t)actual_len);

        char text_buf[MC_STORE_MAX_MSG_TEXT];
        memcpy(text_buf, text_ptr, actual_len);
        text_buf[actual_len] = '\0';

        char path_buf[MC_STORE_PATH_MAX];
        channel_msg_path((uint8_t)chan_slot_id, path_buf, sizeof(path_buf));
        int pos_ch = -1;
        mc_chat_aux_state_t *aux = open_chat_aux_on_store(false, NULL, NULL, (uint8_t)chan_slot_id,
                                                          path_buf, sizeof(path_buf), &pos_ch);
        if (!aux || pos_ch < 0) {
            MC_DIAG_INC(storage_retry_events);
            return MC_INGEST_RETRY_STORAGE;
        }

        chat_msg_fields_t f;
        memset(&f, 0, sizeof(f));
        f.timestamp = recv_ts;
        f.record_uid = compute_incoming_uid_exact(raw, raw_len, entry_ts64);
        f.is_outgoing = 0;
        f.status = MC_MSG_STATUS_OK;
        f.snr = snr;
        memcpy(f.text, text_buf, (size_t)actual_len);
        f.text_len = (uint16_t)actual_len;
        {
            mc_stored_msg_hdr_t ph;
            memset(&ph, 0, sizeof(ph));
            fill_hdr_path_from_raw(raw, raw_len, has_tc, &ph);
            f.path_len_enc = ph.path_len_enc;
            memcpy(f.path_bytes, ph.path_bytes, MC_MAX_PATH_SIZE);
        }

        mc_message_t ui_msg;
        bool dup = false;
        if (append_chat_msg_on_store(path_buf, aux, false, pos_ch, (uint8_t)chan_slot_id, &f, f.record_uid,
                                     &ui_msg, &dup) != ESP_OK) {
            g_mc_diag.sd_last_err = errno;
            return MC_INGEST_RETRY_STORAGE;
        }

        int chan_arr_idx = pos_ch;
        if (dup) {
            ESP_LOGI(TAG, "GRP_TXT replay dedup by record_uid (seq=%lu) — commit without UI duplicate", (unsigned long)ui_msg.seq);
            return MC_INGEST_OK;
        }

        ESP_LOGI(TAG, "GRP_TXT: ch_slot=%d ts=%lu txt=\"%.40s\"", chan_slot_id, (unsigned long)recv_ts, text_buf);
        MC_DIAG_INC(rx_stored);
        if (s_new_msg_callback && mc_ingest_should_notify_ui(MC_INGEST_OK)) {
            s_new_msg_callback(true, chan_arr_idx >= 0 ? chan_arr_idx : chan_slot_id, &ui_msg);
        }
        if (s_client_hook) {
            mc_store_event_info_t info;
            memset(&info, 0, sizeof(info));
            info.kind = MC_STORE_EV_NEW_MSG_CH;
            info.channel_slot = (uint8_t)chan_slot_id;
            info.msg = ui_msg;
            s_client_hook(&info, s_client_hook_user_data);
        }
        return MC_INGEST_OK;
    }

    case MC_TYPE_ADVERT: {
        if ((raw_len - payload_off) < (ADVERT_APPDATA_OFF + 1)) {
            MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
            return MC_INGEST_SKIP;
        }
        const uint8_t *pub_key = &raw[payload_off];
        const uint8_t *timestamp = &raw[payload_off + ADVERT_PUBKEY_SIZE];
        const uint8_t *signature = &raw[payload_off + ADVERT_PUBKEY_SIZE + ADVERT_TS_SIZE];
        const uint8_t *app_data = &raw[payload_off + ADVERT_APPDATA_OFF];
        int app_data_len = raw_len - payload_off - ADVERT_APPDATA_OFF;

        if (memcmp(pub_key, s_identity.pub_key, sizeof(s_identity.pub_key)) == 0) {
            MC_DIAG_INC(rx_skipped_other);
            return MC_INGEST_SKIP;
        }
        if (app_data_len > MC_ADVERT_MAX_APPDATA) app_data_len = MC_ADVERT_MAX_APPDATA;
        if (!advert_signature_ok(pub_key, timestamp, signature, app_data, app_data_len)) {
            MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
            ESP_LOGW(TAG, "ADVERT: forged signature, dropped (prefix=%02X%02X, app_len=%d)", pub_key[0], pub_key[1], app_data_len);
            return MC_INGEST_SKIP;
        }

        uint8_t flags = app_data[0];
        uint8_t contact_type = MC_CONTACT_CHAT;
        switch (flags & 0x0F) {
            case 2: contact_type = MC_CONTACT_REPEATER; break;
            case 3: contact_type = MC_CONTACT_ROOM; break;
            case 4: contact_type = MC_CONTACT_SENSOR; break;
            default: break;
        }
        int ai = 1;
        if (flags & 0x10) ai += 8;
        if (flags & 0x20) ai += 2;
        if (flags & 0x40) ai += 2;
        char name_buf[MC_STORE_MAX_NAME];
        name_buf[0] = '\0';
        if ((flags & 0x80) && ai < app_data_len) {
            int nlen = app_data_len - ai;
            if (nlen >= MC_STORE_MAX_NAME) nlen = MC_STORE_MAX_NAME - 1;
            memcpy(name_buf, &app_data[ai], nlen);
            name_buf[nlen] = '\0';
        }

        bool is_new = false;
        int advert_ci = add_contact_inplace_on_store(pub_key, name_buf, contact_type,
                                                     (int8_t)path_len, snr, &is_new);
        if (out_ptype_for_rc) *out_ptype_for_rc = ptype;
        ESP_LOGI(TAG, "ADVERT: '%s' type=%d flags=0x%02x hops=%d snr=%d new=%d",
                 name_buf, contact_type, flags, path_len, snr, (int)is_new);
        if (s_advert_callback && advert_ci >= 0) {
            s_advert_callback(advert_ci, is_new, s_advert_callback_user_data);
        }
        if (s_client_hook && advert_ci >= 0) {
            mc_store_event_info_t info;
            memset(&info, 0, sizeof(info));
            info.kind = MC_STORE_EV_ADVERT;
            info.is_new_contact = is_new ? 1 : 0;
            memcpy(info.pub_key, pub_key, sizeof(info.pub_key));
            s_client_hook(&info, s_client_hook_user_data);
        }
        if (advert_ci >= 0) {
            MC_DIAG_INC(rx_adverts_processed);
            return MC_INGEST_OK;
        }
        return MC_INGEST_RETRY_STORAGE;
    }

    case MC_TYPE_GRP_DATA:
        MC_DIAG_INC(rx_skipped_other);
        return MC_INGEST_SKIP;
    case MC_TYPE_MULTIPART:
    case MC_TYPE_ACK:
    default:
        MC_DIAG_INC(rx_skipped_other);
        return MC_INGEST_SKIP;
    }
}

static mc_ingest_result_t store_ingest_one(const uint8_t *raw, uint8_t raw_len, int8_t snr,
                                           uint32_t recv_ts, uint64_t entry_ts64, uint8_t *out_ptype)
{
    if (out_ptype) *out_ptype = 0;
    if (!s_inited || !raw || raw_len < 3) {
        MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
        return MC_INGEST_SKIP;
    }
    uint8_t ptype, route, path_len;
    bool has_tc;
    int payload_off = parse_raw_header(raw, raw_len, &ptype, &route, &path_len, &has_tc);
    if (payload_off < 0) {
        MC_DIAG_INC(rx_skipped_decrypt_or_invalid);
        return MC_INGEST_SKIP;
    }
    if (out_ptype) *out_ptype = ptype;

    uint8_t hash8[MC_HASH_SIZE];
    bool dup = seen_check_and_hash(raw, raw_len, payload_off, hash8);
    if (dup) {
        MC_DIAG_INC(rx_skipped_dup);
        return MC_INGEST_SKIP;
    }

    uint8_t ptype_for_rc = ptype;
    mc_ingest_result_t r = ingest_dispatch(raw, raw_len, snr, recv_ts, entry_ts64, ptype, route, path_len,
                                           has_tc, payload_off, &ptype_for_rc);
    if (out_ptype) *out_ptype = ptype_for_rc;
    if (mc_ingest_should_mark_seen(r)) seen_mark_hash(hash8);
    return r;
}

static mc_ingest_result_t store_ingest_from_slot(int slot_idx, uint8_t *out_ptype)
{
    uint8_t raw[MC_MAX_TRANS_UNIT];
    uint8_t raw_len = s_pool[slot_idx].raw_len;
    memcpy(raw, s_pool[slot_idx].data, raw_len);
    int8_t snr = s_pool[slot_idx].snr;
    uint32_t recv_ts = s_pool[slot_idx].timestamp;
    return store_ingest_one(raw, raw_len, snr, recv_ts, (uint64_t)recv_ts, out_ptype);
}

static void store_ingest_batch(int bidx, const uint8_t *data, uint16_t data_len,
                               uint16_t *out_cb, uint16_t *out_items,
                               uint16_t *out_store_err, uint16_t *item_results, uint16_t max_ir)
{
    mc_commit_prefix_t prefix;
    mc_commit_prefix_init(&prefix);

    uint32_t pos = 0;
    uint32_t processed_idx = 0;
    while (pos + MC_BUF_ENTRY_HDR_SIZE <= data_len && !prefix.stopped_on_retry) {
        if ((processed_idx & 0x7u) == 0 && !batch_is_active(bidx)) {
            /* Вызывающий получил таймаут и сделал RX_ABORT — прекращаем остаток окна */
            break;
        }
        mc_buf_entry_hdr_t eh;
        memcpy(&eh, data + pos, MC_BUF_ENTRY_HDR_SIZE);
        if (eh.len == 0 || pos + MC_BUF_ENTRY_HDR_SIZE + eh.len > data_len) {
            MC_DIAG_INC(rx_buf_corrupt_skips);
            ESP_LOGE(TAG, "Corrupt entry in batch window at pos=%lu len=%u", (unsigned long)pos, (unsigned)eh.len);
            break;
        }

        mc_ingest_result_t r = store_ingest_one(data + pos + MC_BUF_ENTRY_HDR_SIZE, eh.len,
                                                eh.snr, (uint32_t)eh.timestamp, eh.timestamp, NULL);
        if (item_results && processed_idx < max_ir) item_results[processed_idx] = (uint16_t)r;
        processed_idx++;

        uint16_t wire = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + eh.len);
        if (!mc_commit_prefix_add(&prefix, wire, r)) break;
        pos += wire;
    }

    /* Один atomic save метаданных на партию. Если SD для meta вернула ошибку, но файлы сообщений
     * уже дописаны — курсор по этим записям всё равно продвигаем (иначе повтор даст дубли в файле),
     * dirty-флаги сохранены и будут повторно записаны следующей партией/барьером перед сном. */
    esp_err_t me = flush_dirty_meta_now();
    if (me != ESP_OK) {
        ESP_LOGW(TAG, "Batch meta save failed (dirty flags retained): err=%d", (int)me);
    }

    *out_cb = prefix.commit_bytes;
    *out_items = prefix.commit_items;
    *out_store_err = prefix.stopped_on_retry ? 1u : 0u;
}

/* ---- Test hooks (только CONFIG_MESHOK_MC_TEST_FAULTS) ---- */

#if CONFIG_MESHOK_MC_TEST_FAULTS
typedef struct {
    uint32_t fail_mask;
    uint32_t fail_on_call;
    uint32_t delay_ms;
    int enospc;
    uint32_t calls[16];
    uint32_t injected;
    int restart_op;          /* этап 4: -1 = выкл, иначе индекс TVF_* для esp_restart() на N-м вызове */
    uint32_t restart_call;   /* 1-based */
    uint32_t restart_calls[16];
} mc_test_vfs_fault_t;

static mc_test_vfs_fault_t s_tvf;
static mc_vfs_ops_t s_vfs_fault_table;

enum {
    TVF_OPEN = 0, TVF_WRITE, TVF_FFLUSH, TVF_CLOSE, TVF_RENAME, TVF_COUNT
};
#define TVF_FAIL_OPEN   (1u << TVF_OPEN)
#define TVF_FAIL_WRITE  (1u << TVF_WRITE)
#define TVF_FAIL_FFLUSH (1u << TVF_FFLUSH)
#define TVF_FAIL_CLOSE  (1u << TVF_CLOSE)
#define TVF_FAIL_RENAME (1u << TVF_RENAME)

static void tvf_maybe_restart(int op_idx)
{
    if (s_tvf.restart_op != op_idx) return;
    uint32_t cnt = ++s_tvf.restart_calls[op_idx];
    if (cnt == s_tvf.restart_call && s_tvf.restart_call > 0) {
        s_tvf.restart_op = -1; /* защита от повторного входа до сброса */
        ESP_LOGE(TAG, "S4_CRASH_NOW op=%d call=%u — calling esp_restart()", op_idx, (unsigned)cnt);
        vTaskDelay(pdMS_TO_TICKS(200)); /* сливает USB-JTAG TX FIFO до сброса */
        esp_restart();
    }
}

static bool tvf_should_fail(int op_idx)
{
    uint32_t bit = 1u << op_idx;
    s_tvf.calls[op_idx]++;
    if (!(s_tvf.fail_mask & bit)) return false;
    if (s_tvf.fail_on_call == 0 || s_tvf.calls[op_idx] == s_tvf.fail_on_call) {
        s_tvf.injected++;
        return true;
    }
    return false;
}

static void tvf_delay(void)
{
    if (s_tvf.delay_ms > 0) vTaskDelay(pdMS_TO_TICKS(s_tvf.delay_ms));
}

static void *tvf_open(void *ctx, const char *path, const char *mode)
{
    (void)ctx;
    tvf_maybe_restart(0);
    if (tvf_should_fail(TVF_OPEN)) { errno = s_tvf.enospc ? ENOSPC : EIO; return NULL; }
    return mc_vfs_posix_ops()->open(NULL, path, mode);
}
static int64_t tvf_read(void *ctx, void *fh, void *buf, uint32_t len)
{ (void)ctx; return mc_vfs_posix_ops()->read(NULL, fh, buf, len); }
static int64_t tvf_write(void *ctx, void *fh, const void *buf, uint32_t len)
{
    (void)ctx;
    tvf_maybe_restart(1);
    tvf_delay();
    if (tvf_should_fail(TVF_WRITE)) { errno = s_tvf.enospc ? ENOSPC : EIO; return -1; }
    return mc_vfs_posix_ops()->write(NULL, fh, buf, len);
}
static int tvf_fflush(void *ctx, void *fh)
{
    (void)ctx;
    tvf_maybe_restart(2);
    if (tvf_should_fail(TVF_FFLUSH)) { errno = s_tvf.enospc ? ENOSPC : EIO; return -1; }
    return mc_vfs_posix_ops()->fflush(NULL, fh);
}
static int tvf_close(void *ctx, void *fh)
{
    tvf_maybe_restart(3);
    (void)ctx;
    if (tvf_should_fail(TVF_CLOSE)) {
        mc_vfs_posix_ops()->close(NULL, fh);
        errno = s_tvf.enospc ? ENOSPC : EIO;
        return -1;
    }
    return mc_vfs_posix_ops()->close(NULL, fh);
}
static int64_t tvf_lseek(void *ctx, void *fh, int64_t offset, int whence)
{ (void)ctx; return mc_vfs_posix_ops()->lseek(NULL, fh, offset, whence); }
static int64_t tvf_size(void *ctx, void *fh)
{ (void)ctx; return mc_vfs_posix_ops()->size(NULL, fh); }
static int tvf_rename(void *ctx, const char *oldp, const char *newp)
{
    tvf_maybe_restart(4);
    (void)ctx;
    tvf_delay();
    if (tvf_should_fail(TVF_RENAME)) { errno = s_tvf.enospc ? ENOSPC : EIO; return -1; }
    return mc_vfs_posix_ops()->rename(NULL, oldp, newp);
}
static int tvf_remove(void *ctx, const char *p)
{ (void)ctx; return mc_vfs_posix_ops()->remove(NULL, p); }
static int tvf_stat(void *ctx, const char *p, int64_t *sz)
{ (void)ctx; return mc_vfs_posix_ops()->stat(NULL, p, sz); }
static int tvf_ftruncate(void *ctx, void *fh, int64_t len)
{ (void)ctx; return mc_vfs_posix_ops()->ftruncate(NULL, fh, len); }
static int tvf_fsync(void *ctx, void *fh)
{ return tvf_fflush(ctx, fh); }

void meshcore_storage_test_set_base_dir(const char *dir)
{
    s_active_base_dir = (dir && dir[0]) ? dir : BASE_DIR;
    if (strcmp(s_active_base_dir, BASE_DIR) == 0) {
#ifdef CONFIG_MESHOK_MC_STORAGE_V2_MIGRATE
        s_migrate_v2_runtime = true;
#else
        s_migrate_v2_runtime = false;
#endif
    } else {
        s_migrate_v2_runtime = false; /* изолированные песочницы по умолчанию проверяют v1-compat */
    }
    ensure_dir(s_active_base_dir);
    char sub[80];
    snprintf(sub, sizeof(sub), "%s/chat", s_active_base_dir);
    ensure_dir(sub);
    snprintf(sub, sizeof(sub), "%s/chan", s_active_base_dir);
    ensure_dir(sub);
}

void meshcore_storage_test_restart_set(int op_idx, uint32_t call_n)
{
    meshcore_storage_test_fault_set(0, 0, 0, false); /* ставит s_vfs_fault_table и сбрасывает s_tvf */
    s_tvf.restart_op = op_idx;
    s_tvf.restart_call = call_n;
    if (op_idx >= 0 && call_n > 0) s_vfs = s_vfs_fault_table;
}

void meshcore_storage_test_restart_clear(void)
{
    meshcore_storage_test_fault_set(0, 0, 0, false);
}
uint32_t meshcore_storage_test_restart_calls_seen(int op_idx)
{
    if (op_idx < 0 || op_idx >= 16) return 0;
    return s_tvf.restart_calls[op_idx];
}

void meshcore_storage_test_set_persistent_write_fault(bool enable)
{
    if (enable) {
        meshcore_storage_test_fault_set(TVF_FAIL_WRITE | TVF_FAIL_FFLUSH | TVF_FAIL_RENAME, 0, 0, false);
    } else {
        meshcore_storage_test_fault_set(0, 0, 0, false);
        mc_fs_latch_clear(fs_ctx());
    }
}

void meshcore_storage_test_fault_set(uint32_t fail_mask, uint32_t fail_on_call, uint32_t delay_ms, bool enospc)
{
    memset(&s_tvf, 0, sizeof(s_tvf));
    s_tvf.restart_op = -1;
    s_tvf.fail_mask = fail_mask;
    s_tvf.fail_on_call = fail_on_call;
    s_tvf.delay_ms = delay_ms;
    s_tvf.enospc = enospc ? 1 : 0;

    static const mc_vfs_ops_t table = {
        .ctx = NULL, .open = tvf_open, .read = tvf_read, .write = tvf_write,
        .fflush = tvf_fflush, .close = tvf_close, .lseek = tvf_lseek, .size = tvf_size,
        .rename = tvf_rename, .remove = tvf_remove, .stat = tvf_stat, .ftruncate = tvf_ftruncate,
        .fsync = tvf_fsync,
    };
    s_vfs_fault_table = table;
    if (fail_mask == 0 && delay_ms == 0) s_vfs = *(mc_vfs_posix_ops());
    else s_vfs = s_vfs_fault_table;
}

uint32_t meshcore_storage_test_fault_get_injected(void) { return s_tvf.injected; }

int meshcore_storage_test_clean_retention_slot(uint8_t slot, uint32_t cutoff_ts)
{
    if (!s_inited) return -1;
    if (on_store_task()) return store_clean_retention_inplace(slot, cutoff_ts);
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_CLEAN_RETENTION, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return -1;
    s_pool[idx].channel_slot = (int16_t)slot;
    s_pool[idx].cutoff_ts = cutoff_ts;
    int res = -1;
    esp_err_t err = common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, &res);
    return (err == ESP_OK) ? res : -1;
}

int meshcore_storage_test_write_v1_chat(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                       int count, uint32_t ts_base, uint32_t unread_v1)
{
    if (!s_inited || count < 0 || count > 200) return -1;
    char path[MC_STORE_PATH_MAX];
    int pos = find_chat_pos_and_path_on_store(is_dm, pub_key32, NULL, channel_slot, path, sizeof(path));
    if (pos < 0) return -2;
    int64_t old_sz = mc_fs_file_size(fs_ctx(), path);
    (void)old_sz;
    if (mc_fs_remove_file(fs_ctx(), path) != 0) return -3;
    for (int i = 0; i < count; i++) {
        char txt[80];
        int tl = snprintf(txt, sizeof(txt), "V1FIX-%d-u%d-%d", i, (int)(ts_base % 1000), i);
        mc_stored_msg_hdr_t h;
        memset(&h, 0, sizeof(h));
        h.timestamp = ts_base + (uint32_t)i * 10u;
        h.msg_index = (uint32_t)i;
        h.is_outgoing = (i % 3 == 1) ? 1 : 0;
        h.status = h.is_outgoing ? MC_MSG_STATUS_SENT : MC_MSG_STATUS_OK;
        h.snr = -8;
        h.text_len = (uint8_t)tl;
        memcpy(h.sender_prefix, s_identity.pub_key_prefix, 6);
        if (mc_fs_v1_append(fs_ctx(), path, &h, txt, (uint16_t)tl) != MC_STORE_OK) return -4;
    }
    uint32_t lri = (unread_v1 == 0 || count == 0) ? ((count > 0) ? (uint32_t)(count - 1) : 0u) : ((uint32_t)(count - 1) - unread_v1);
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(2000));
    if (is_dm && pos < s_contact_count) {
        s_contacts[pos].total_msgs = (uint16_t)count;
        s_contacts[pos].unread_count = (uint16_t)unread_v1;
        s_contacts[pos].last_read_msg_index = lri;
        s_caux[pos].fmt_v2 = 0;
        s_caux[pos].fmt_known = 1;
        s_caux[pos].ex.stored_count = (uint32_t)count;
        s_caux[pos].ex.unread_count = unread_v1;
        s_caux[pos].ex.last_read_seq = (unread_v1 == 0 || count == 0) ? (uint32_t)count : (lri + 1u);
        s_caux[pos].ex.next_seq = (uint32_t)count + 1u;
        s_meta_dirty_contacts = true;
    } else if (!is_dm) {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == channel_slot) {
                s_channels[i].total_msgs = (uint16_t)count;
                s_channels[i].unread_count = (uint16_t)unread_v1;
                s_channels[i].last_read_msg_index = lri;
                s_meta_dirty_channels = true;
                break;
            }
        }
        s_chaux[channel_slot].fmt_v2 = 0;
        s_chaux[channel_slot].fmt_known = 1;
        s_chaux[channel_slot].ex.stored_count = (uint32_t)count;
        s_chaux[channel_slot].ex.unread_count = unread_v1;
        s_chaux[channel_slot].ex.last_read_seq = (unread_v1 == 0 || count == 0) ? (uint32_t)count : (lri + 1u);
        s_chaux[channel_slot].ex.next_seq = (uint32_t)count + 1u;
    }
    xSemaphoreGive(s_storage_mutex);
    if (is_dm) { save_contacts_now(); } else { save_channels_now(); }
    return 0;
}

void meshcore_storage_test_enable_v2_mode(bool enable)
{
    s_migrate_v2_runtime = enable;
    if (enable && !store_v2_space_gate_ok("test_enable_v2_mode")) return;
    if (enable) s_meta_v2_format = true;
    if (s_v2_cache) {
        for (int si = 0; si < MC_V2_INDEX_CACHE_HARD_MAX; si++) s_v2_cache->slots[si].loaded = false;
    }
}

void meshcore_storage_test_reload_from_disk(void)
{
    if (!s_inited || on_store_task()) return;
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_TEST_RELOAD, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx >= 0) common_end(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, NULL);
}

void meshcore_storage_test_get_load_errors(bool *contacts_err, bool *channels_err)
{
    if (contacts_err) *contacts_err = s_contacts_load_error;
    if (channels_err) *channels_err = s_channels_load_error;
}
#else
void meshcore_storage_test_set_base_dir(const char *dir) { (void)dir; }
void meshcore_storage_test_fault_set(uint32_t fail_mask, uint32_t fail_on_call, uint32_t delay_ms, bool enospc)
{ (void)fail_mask; (void)fail_on_call; (void)delay_ms; (void)enospc; }
void meshcore_storage_test_set_persistent_write_fault(bool enable) { (void)enable; }
uint32_t meshcore_storage_test_fault_get_injected(void) { return 0; }
void meshcore_storage_test_restart_set(int op_idx, uint32_t call_n) { (void)op_idx; (void)call_n; }
void meshcore_storage_test_restart_clear(void) {}
uint32_t meshcore_storage_test_restart_calls_seen(int op_idx) { (void)op_idx; return 0; }
void meshcore_storage_test_reload_from_disk(void) {}
void meshcore_storage_test_enable_v2_mode(bool enable) { (void)enable; }
void meshcore_storage_test_get_load_errors(bool *contacts_err, bool *channels_err)
{ if (contacts_err) *contacts_err = false; if (channels_err) *channels_err = false; }
#endif

bool meshcore_storage_is_inited(void) { return s_inited; }

int meshcore_storage_init(void)
{
    if (s_inited) return 0;

    if (!s_storage_mutex) s_storage_mutex = xSemaphoreCreateMutexStatic(&s_storage_mutex_buf);
    if (!s_pool_mutex) s_pool_mutex = xSemaphoreCreateMutexStatic(&s_pool_mutex_buf);
    if (!s_acl_pass_mutex) s_acl_pass_mutex = xSemaphoreCreateMutexStatic(&s_acl_pass_mutex_buf);
    if (!s_storage_mutex || !s_pool_mutex || !s_acl_pass_mutex) return -1;

    s_contacts = (mc_contact_t *)heap_caps_malloc(sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_contact_snap = (mc_contact_t *)heap_caps_malloc(sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_load_staging = (mc_message_t *)heap_caps_malloc(sizeof(mc_message_t) * MC_LOAD_STAGING_MAX,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_acl_snap = (mc_acl_snap_item_t *)heap_caps_malloc(sizeof(mc_acl_snap_item_t) * MC_STORE_MAX_CONTACTS,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pool = (mc_store_slot_t *)heap_caps_calloc(MC_STORE_POOL_SIZE, sizeof(mc_store_slot_t),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_batch_pool = (mc_batch_slot_t *)heap_caps_calloc(MC_BATCH_POOL_SIZE, sizeof(mc_batch_slot_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_contacts || !s_contact_snap || !s_load_staging || !s_acl_snap || !s_pool || !s_batch_pool) {
        ESP_LOGE(TAG, "Failed to allocate storage pools in PSRAM");
        return -1;
    }
    s_caux = (mc_chat_aux_state_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_chat_aux_state_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_meta_c_ex = (mc_chat_meta_extra_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_chat_meta_extra_t),
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_contact_ex_snap = (mc_chat_meta_extra_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_chat_meta_extra_t),
                                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_fs_scratch = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_page_recs = (mc_store_msg_rec_t *)heap_caps_calloc(MC_LOAD_STAGING_MAX, sizeof(mc_store_msg_rec_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_v2_cache = (mc_v2_index_cache_t *)heap_caps_calloc(1, sizeof(mc_v2_index_cache_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_caux || !s_meta_c_ex || !s_contact_ex_snap || !s_fs_scratch || !s_page_recs || !s_v2_cache) {
        ESP_LOGE(TAG, "Failed to allocate stage-4 store FS buffers in PSRAM");
        return -1;
    }
    mc_v2_cache_init(s_v2_cache, CONFIG_MESHOK_MC_INDEX_LRU_SLOTS);
    mc_store_fs_init(&s_fs_ctx, &s_vfs, s_fs_scratch, 16384, store_fs_alloc_psram, store_fs_free_psram, NULL);
    s_fs_ctx.get_free_bytes = store_fs_get_free_bytes;
    s_fs_ctx.vfs = &s_vfs;
    /* alloc/free callbacks для модулей: обёртки PSRAM через статические функции ниже */
    #ifdef CONFIG_MESHOK_MC_STORAGE_V2_MIGRATE
    s_migrate_v2_runtime = true;
#else
    s_migrate_v2_runtime = false;
#endif

    memset(s_contacts, 0, sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS);
    memset(s_contact_snap, 0, sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS);
    for (int i = 0; i < MC_STORE_POOL_SIZE; i++) {
        s_pool[i].done_sem = xSemaphoreCreateBinaryStatic(&s_slot_sem_buf[i]);
        if (!s_pool[i].done_sem) return -1;
    }
    for (int i = 0; i < MC_BATCH_POOL_SIZE; i++) {
        s_batch_pool[i].done_sem = xSemaphoreCreateBinaryStatic(&s_batch_sem_buf[i]);
        if (!s_batch_pool[i].done_sem) return -1;
    }

    s_acl_wake_sem = xSemaphoreCreateBinaryStatic(&s_acl_wake_sem_buf);
    if (!s_acl_wake_sem) return -1;

    s_storage_queue = xQueueCreate(MC_STORE_QUEUE_LEN, sizeof(mc_storage_desc_t));
    if (!s_storage_queue) return -1;

    s_vfs = *(mc_vfs_posix_ops());

    init_save_timer();

    /* storage_task запускается ДО первого монтирования SD: MOUNT_SD и вся инициализация
     * файловой структуры/метаданных SD выполняются на storage_task (R2). */
    if (xTaskCreatePinnedToCore(storage_task, "mc_storage", 12288, NULL, 5, &s_storage_task_handle, 1) != pdPASS) {
        return -1;
    }
    esp_err_t mnt_err = meshcore_storage_mount_sd(CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (mnt_err != ESP_OK) {
        ESP_LOGE(TAG, "initial MOUNT_SD failed: %s — continuing degraded (P4)", esp_err_to_name(mnt_err));
    }
    if (!s_identity_load_done) {
        /* SD недоступна: ключи/имя/scope грузим из NVS на вызывающем потоке (SD-файлы не трогаем). */
        load_identity();
        load_install_salt();
        s_identity_load_done = true;
    }
    s_inited = true;
    if (s_store_fs_init_done && s_migrate_v2_runtime && s_meta_v2_format) {
        esp_err_t fb = meshcore_storage_flush_barrier(CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
        if (fb != ESP_OK) ESP_LOGW(TAG, "initial v2 metadata save barrier failed: %d", (int)fb);
    }
    /* Default Public channel (hash 0x11) */
    {
        static const uint8_t public_psk[16] = {
            0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
            0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72
        };
        bool has_public = false;
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].hash == 0x11) { has_public = true; break; }
        }
        if (!has_public && s_channel_count < MC_STORE_MAX_CHANNELS) {
            int slot = -1;
            for (int i = 0; i < MC_STORE_MAX_CHANNELS; i++) {
                if (s_channels[i].name[0] == '\0') { slot = i; break; }
            }
            if (slot < 0) slot = s_channel_count;
            meshcore_storage_set_channel((uint8_t)slot, "Public", public_psk, 16);
        }
    }

    if (xTaskCreatePinnedToCore(mc_acl_task, "mc_acl", 8192, NULL, 4, &s_acl_task_handle, 1) != pdPASS) {
        s_inited = false;
        return -1;
    }

    ESP_LOGI(TAG, "Storage init: %d contacts, %d channels, identity='%s' pools_psram=%u+%u B load_err=%d/%d",
             s_contact_count, s_channel_count, s_identity.name,
             (unsigned)(sizeof(mc_store_slot_t) * MC_STORE_POOL_SIZE),
             (unsigned)(sizeof(mc_batch_slot_t) * MC_BATCH_POOL_SIZE),
             (int)s_contacts_load_error, (int)s_channels_load_error);
    return 0;
}

void meshcore_storage_get_task_stack_hwm_words(uint32_t *store_words, uint32_t *acl_words)
{
    if (store_words) *store_words = s_storage_task_handle ? (uint32_t)uxTaskGetStackHighWaterMark(s_storage_task_handle) : 0;
    if (acl_words) *acl_words = s_acl_task_handle ? (uint32_t)uxTaskGetStackHighWaterMark(s_acl_task_handle) : 0;
}

/* ================================================================ */
/* TX packet builders                                                 */
/* ================================================================ */

/*
 * Build a MeshCore ADVERT flood packet announcing our identity.
 *
 * Wire format:
 *   [header:1][path_len:1=0][pub_key:32][timestamp:4][signature:64][app_data...]
 * app_data:
 *   [flags:1 = ADV_TYPE_CHAT|ADV_NAME_MASK = 0x81][name bytes]
 *
 * Returns total byte count written to `out`, or -1 on error.
 */
int meshcore_tx_build_advert(uint8_t *out, int max_len)
{
    if (!s_inited || !out) return -1;

    /* Build app_data: flags + name (no null terminator in wire format) */
    uint8_t app_data[34];
    int ai = 0;
    app_data[ai++] = 0x01 | 0x80;  /* ADV_TYPE_CHAT | ADV_NAME_MASK */
    int name_len = (int)strnlen(s_identity.name, MC_STORE_MAX_NAME - 1);
    if (name_len > 31) name_len = 31;
    memcpy(&app_data[ai], s_identity.name, name_len);
    ai += name_len;

    /* Payload (after path): pub_key(32) + ts(4) + sig(64) + app_data */
    uint8_t payload[32 + 4 + 64 + 34];
    int pl = 0;
    memcpy(&payload[pl], s_identity.pub_key, 32); pl += 32;

    uint32_t ts = meshcore_timestamp();
    memcpy(&payload[pl], &ts, 4); pl += 4;

    int sig_off = pl; pl += 64;                 /* signature placeholder */
    memcpy(&payload[pl], app_data, ai); pl += ai;

    /* Sign: message = pub_key + timestamp + app_data */
    uint8_t msg[32 + 4 + 34];
    int ml = 0;
    memcpy(&msg[ml], s_identity.pub_key, 32); ml += 32;
    memcpy(&msg[ml], &ts, 4); ml += 4;
    memcpy(&msg[ml], app_data, ai); ml += ai;
    ed25519_sign(&payload[sig_off], msg, (size_t)ml,
                 s_identity.pub_key, s_identity.prv_key);

    bool scoped = scope_key_nonzero(s_scope_key);
    int total = (scoped ? 6 : 2) + pl;
    if (total > max_len || pl > MC_MAX_PACKET_PAYLOAD) return -1;

    int i = 0;
    if (scoped) {
        out[i++] = (uint8_t)((MC_TYPE_ADVERT << MC_PH_TYPE_SHIFT) | MC_ROUTE_TRANSPORT_FLOOD);
        uint16_t code = mc_calc_transport_code(s_scope_key, MC_TYPE_ADVERT, payload, (uint8_t)pl);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    } else {
        out[i++] = (uint8_t)((MC_TYPE_ADVERT << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    }
    out[i++] = mc_path_encode(s_hash_size, 0);  /* path_len: empty path with current hash_size */
    memcpy(&out[i], payload, pl); i += pl;

    ESP_LOGI(TAG, "TX ADVERT: name='%s' len=%d scoped=%d", s_identity.name, i, (int)scoped);
    return i;
}

/*
 * Build a MeshCore GRP_TXT flood packet to a channel.
 *
 * Inner plaintext (before encryption):
 *   [timestamp:4][txt_type:1=0][sender_name ": " text]
 * Payload:
 *   [chan_hash:1][HMAC:2][AES-128-ECB ciphertext...]
 *
 * Returns total byte count or -1 on error.
 */
int meshcore_tx_build_group_text(uint8_t *out, int max_len,
                                  const mc_channel_t *ch, const char *text)
{
    if (!s_inited || !out || !ch || !text) return -1;

    /* Build inner plaintext */
    uint8_t inner[5 + 160 + 32];
    int ii = 0;
    uint32_t ts = meshcore_timestamp();
    memcpy(&inner[ii], &ts, 4); ii += 4;
    inner[ii++] = 0;  /* TXT_TYPE_PLAIN */

    /* "SenderName: " prefix */
    int pfx = snprintf((char *)&inner[ii], sizeof(inner) - (size_t)ii - 1,
                        "%s: ", s_identity.name);
    if (pfx > 0) ii += pfx;

    /* message text (plaintext <= 176 B so payload stays within MAX_PACKET_PAYLOAD=184) */
    int tlen = (int)strlen(text);
    int room = 176 - ii;
    if (room > (int)sizeof(inner) - ii - 1) room = (int)sizeof(inner) - ii - 1;
    if (room < 0) room = 0;
    if (tlen > room) tlen = room;
    memcpy(&inner[ii], text, tlen);
    ii += tlen;
    /* NOTE: null terminator NOT included in data_len per MeshCore convention */

    /* Encrypt: [chan_hash:1][MAC:2][ciphertext] */
    uint8_t payload[256];
    int pi = 0;
    payload[pi++] = ch->hash;  /* PATH_HASH_SIZE = 1 */
    pi += mc_encrypt_then_mac(ch->psk, &payload[pi], inner, ii);

    uint8_t scope_key[16];
    bool scoped = meshcore_storage_resolve_channel_scope_key(ch, scope_key);
    int hdr_bytes = scoped ? 6 : 2;  /* header + [transport_codes:4] + path_len */
    if (pi > MC_MAX_PACKET_PAYLOAD || hdr_bytes + pi > max_len) return -1;

    int i = 0;
    if (scoped) {
        out[i++] = (uint8_t)((MC_TYPE_GRP_TXT << MC_PH_TYPE_SHIFT) | MC_ROUTE_TRANSPORT_FLOOD);
        uint16_t code = mc_calc_transport_code(scope_key, MC_TYPE_GRP_TXT, payload, (uint8_t)pi);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    } else {
        out[i++] = (uint8_t)((MC_TYPE_GRP_TXT << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    }
    out[i++] = mc_path_encode(s_hash_size, 0);  /* path_len: empty path with current hash_size */
    memcpy(&out[i], payload, pi); i += pi;

    ESP_LOGI(TAG, "TX GRP_TXT: chan=%s hash=0x%02x len=%d scoped=%d",
             ch->name, ch->hash, i, (int)scoped);
    return i;
}

/*
 * Build a MeshCore TXT_MSG flood packet to a contact.
 * Requires contact.pub_key[32] to be populated (from an ADVERT).
 *
 * Inner plaintext:
 *   [timestamp:4][attempt:1=0][text]
 * Payload:
 *   [dest_hash:1][src_hash:1][HMAC:2][AES-128-ECB ciphertext...]
 *
 * Returns total byte count or -1 on error.
 */
int meshcore_tx_build_contact_text(uint8_t *out, int max_len,
                                    const mc_contact_t *c, const char *text)
{
    if (!s_inited || !out || !c || !text) return -1;

    if (!contact_has_usable_pubkey(c)) {
        ESP_LOGW(TAG, "TX TXT_MSG: incomplete pub_key for contact '%s'", c->name);
        return -1;
    }

    /* ECDH: our_prv_key + their_pub_key → shared_secret[32] */
    uint8_t shared[32];
    ed25519_key_exchange(shared, c->pub_key, s_identity.prv_key);

    /* Inner: timestamp(4) + attempt(1) + text */
    int tlen = (int)strlen(text);
    if (tlen > 155) tlen = 155;
    uint8_t inner[5 + 156];
    int ii = 0;
    uint32_t ts = meshcore_timestamp();
    memcpy(&inner[ii], &ts, 4); ii += 4;
    inner[ii++] = 0;  /* attempt = 0 */
    memcpy(&inner[ii], text, tlen); ii += tlen;

    /* Payload: dest_hash(1) + src_hash(1) + encryptThenMAC
     * NOTE: TXT_MSG dest_hash/src_hash always 1 byte (MeshCore Larson compat)
     * Path hash_size (s_hash_size) is separate — used for routing only. */
    uint8_t payload[256];
    int pi = 0;
    memcpy(&payload[pi], c->pub_key, MC_TXT_MSG_HASH_SIZE); pi += MC_TXT_MSG_HASH_SIZE; /* dest_hash */
    memcpy(&payload[pi], s_identity.pub_key, MC_TXT_MSG_HASH_SIZE); pi += MC_TXT_MSG_HASH_SIZE; /* src_hash */
    pi += mc_encrypt_then_mac(shared, &payload[pi], inner, ii);

    bool scoped = scope_key_nonzero(s_scope_key);
    int hdr_bytes = scoped ? 6 : 2;
    if (pi > MC_MAX_PACKET_PAYLOAD || hdr_bytes + pi > max_len) return -1;

    int i = 0;
    if (scoped) {
        out[i++] = (uint8_t)((MC_TYPE_TXT_MSG << MC_PH_TYPE_SHIFT) | MC_ROUTE_TRANSPORT_FLOOD);
        uint16_t code = mc_calc_transport_code(s_scope_key, MC_TYPE_TXT_MSG, payload, (uint8_t)pi);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    } else {
        out[i++] = (uint8_t)((MC_TYPE_TXT_MSG << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    }
    out[i++] = mc_path_encode(MC_TXT_MSG_HASH_SIZE, 0);  /* path_len: TXT_MSG always uses hash_size=1 */
    memcpy(&out[i], payload, pi); i += pi;

    ESP_LOGI(TAG, "TX TXT_MSG: to '%s' len=%d scoped=%d", c->name, i, (int)scoped);
    return i;
}

void meshcore_storage_set_new_msg_callback(meshcore_new_msg_callback_t cb)
{
    s_new_msg_callback = cb;
}

void meshcore_storage_set_advert_callback(meshcore_advert_callback_t cb, void *user_data)
{
    s_advert_callback = cb;
    s_advert_callback_user_data = user_data;
}

/* ---- Этап 2: snapshot helpers и клиентский хук (значения-копии под mutex, без сырых указателей) ---- */

void meshcore_storage_set_client_event_hook(meshcore_storage_client_hook_t cb, void *user_data)
{
    s_client_hook_user_data = user_data;
    __atomic_store_n(&s_client_hook, cb, __ATOMIC_RELEASE);
}

bool meshcore_storage_snapshot_identity(mc_identity_t *out)
{
    if (!out) return false;
    if (!s_storage_mutex) {
        memcpy(out, &s_identity, sizeof(*out));
        return true;
    }
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return false;
    memcpy(out, &s_identity, sizeof(*out));
    xSemaphoreGive(s_storage_mutex);
    return true;
}

int meshcore_storage_snapshot_contacts(mc_contact_t *out, uint16_t max_count,
                                       uint16_t *out_total, uint32_t *out_gen, uint32_t timeout_ms)
{
    if (!s_contacts || !s_storage_mutex || !out_total) return -1;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(timeout_ms)) != pdTRUE) return -1;
    uint16_t total = (uint16_t)s_contact_count;
    uint16_t n = (max_count < total) ? max_count : total;
    if (n > 0 && out) memcpy(out, s_contacts, (size_t)n * sizeof(mc_contact_t));
    *out_total = total;
    if (out_gen) *out_gen = (uint32_t)__atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED);
    xSemaphoreGive(s_storage_mutex);
    return n;
}

uint32_t meshcore_storage_contacts_generation(void)
{
    return (uint32_t)__atomic_load_n(&s_contact_list_gen, __ATOMIC_RELAXED);
}

bool meshcore_storage_find_contact_by_key(const uint8_t pub_key32[32], mc_contact_t *out, int *out_index)
{
    if (!pub_key32 || !s_contacts || !s_storage_mutex) return false;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return false;
    int ci = find_contact_index_by_full_key_locked(pub_key32);
    if (ci >= 0) {
        if (out) memcpy(out, &s_contacts[ci], sizeof(mc_contact_t));
        if (out_index) *out_index = ci;
    } else if (out_index) {
        *out_index = -1;
    }
    xSemaphoreGive(s_storage_mutex);
    return ci >= 0;
}

int meshcore_storage_snapshot_channels(mc_channel_t *out, uint8_t max_count, uint8_t *out_count)
{
    if (!s_storage_mutex || !out_count) return -1;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return -1;
    uint8_t total = (uint8_t)s_channel_count;
    uint8_t n = (max_count < total) ? max_count : total;
    if (n > 0 && out) memcpy(out, s_channels, (size_t)n * sizeof(mc_channel_t));
    *out_count = total;
    xSemaphoreGive(s_storage_mutex);
    return (int)n;
}

bool meshcore_storage_find_channel_by_slot(uint8_t slot, mc_channel_t *out, int *out_pos)
{
    if (!s_storage_mutex) return false;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return false;
    bool found = false;
    for (int i = 0; i < s_channel_count; i++) {
        if (s_channels[i].index == slot) {
            if (out) memcpy(out, &s_channels[i], sizeof(mc_channel_t));
            if (out_pos) *out_pos = i;
            found = true;
            break;
        }
    }
    if (!found && out_pos) *out_pos = -1;
    xSemaphoreGive(s_storage_mutex);
    return found;
}

bool meshcore_storage_snapshot_settings_ram(uint8_t *hash_size, uint8_t *auto_add_mode,
                                            char *scope_name, size_t scope_size, bool *scope_active)
{
    if (!s_storage_mutex) return false;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return false;
    if (hash_size) *hash_size = s_hash_size;
    if (auto_add_mode) *auto_add_mode = s_auto_add_mode;
    if (scope_name && scope_size > 0) {
        strncpy(scope_name, s_scope_name, scope_size - 1);
        scope_name[scope_size - 1] = '\0';
    }
    if (scope_active) *scope_active = scope_key_nonzero(s_scope_key);
    xSemaphoreGive(s_storage_mutex);
    return true;
}

int meshcore_storage_snapshot_regions(char out[][MC_SCOPE_NAME_LEN], uint8_t max_count, uint8_t *out_count)
{
    if (!s_storage_mutex || !out_count) return -1;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return -1;
    uint8_t total = (uint8_t)s_known_region_count;
    uint8_t n = (max_count < total) ? max_count : total;
    for (uint8_t i = 0; i < n; i++) {
        if (out) memcpy(out[i], s_known_regions[i], MC_SCOPE_NAME_LEN);
    }
    *out_count = total;
    xSemaphoreGive(s_storage_mutex);
    return (int)n;
}

int meshcore_storage_find_region_index(const char *bare_or_hash_name)
{
    if (!bare_or_hash_name || !s_storage_mutex) return -1;
    const char *bare = bare_or_hash_name;
    while (*bare == ' ') bare++;
    if (*bare == '#') bare++;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return -1;
    int found = -1;
    for (int i = 0; i < s_known_region_count; i++) {
        if (strcmp(s_known_regions[i], bare) == 0) { found = i; break; }
    }
    xSemaphoreGive(s_storage_mutex);
    return found;
}

bool meshcore_storage_set_contact_favorite_by_key(const uint8_t pub_key32[32], bool favorite)
{
    if (!pub_key32 || !s_storage_mutex || !s_inited) return false;
    bool changed = false;
    bool found = false;
    if (xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500)) != pdTRUE) return false;
    int ci = find_contact_index_by_full_key_locked(pub_key32);
    if (ci >= 0) {
        found = true;
        mc_contact_t *c = &s_contacts[ci];
        uint8_t nf = favorite ? (uint8_t)(c->flags | MC_CONTACT_FLAG_FAVORITE)
                              : (uint8_t)(c->flags & (uint8_t)~MC_CONTACT_FLAG_FAVORITE);
        if (nf != c->flags) {
            c->flags = nf;
            s_meta_dirty_contacts = true;
            changed = true;
        }
    }
    xSemaphoreGive(s_storage_mutex);
    if (changed) schedule_save_contacts(false);
    return found;
}

bool meshcore_storage_remove_contact_by_key(const uint8_t pub_key32[32])
{
    if (!pub_key32 || !s_inited) return false;
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_REMOVE_CONTACT, &gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
    if (idx < 0) return false;
    s_pool[idx].contact_idx = -2; /* маркер поиска по полному pub_key на storage_task */
    memcpy(s_pool[idx].pub_key, pub_key32, MC_STORE_PUB_KEY_LEN);
    int res = -1;
    esp_err_t err = common_end_ex(idx, gen, CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS, &res, NULL, NULL);
    return (err == ESP_OK && res == 0);
}

int meshcore_storage_query_chat_page_ex(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                        mc_message_t *msgs, int max_msgs, uint32_t offset_from_newest,
                                        uint32_t expected_generation,
                                        uint32_t *out_total_stored, uint32_t *out_generation, uint32_t timeout_ms)
{
    if (out_total_stored) *out_total_stored = 0;
    if (out_generation) *out_generation = 0;
    if (!s_inited || !msgs || max_msgs <= 0 || !s_storage_mutex) return -1;
    if (max_msgs > MC_LOAD_STAGING_MAX) max_msgs = MC_LOAD_STAGING_MAX;
    if (is_dm && !pub_key32) return -1;

    int ci = -1;
    uint32_t timeout_ms_local = timeout_ms ? timeout_ms : CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(1000));
    if (is_dm) ci = find_contact_index_by_full_key_locked(pub_key32);
    else {
        for (int i = 0; i < s_channel_count; i++) {
            if (s_channels[i].index == channel_slot) { ci = i; break; }
        }
    }
    xSemaphoreGive(s_storage_mutex);
    if (ci < 0) return -2;

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_LOAD_CHAT_PAGE, &gen, timeout_ms_local);
    if (idx < 0) return -1;

    s_pool[idx].is_dm = is_dm ? 1 : 0;
    s_pool[idx].contact_idx = is_dm ? (int16_t)ci : (int16_t)-1;
    s_pool[idx].channel_slot = is_dm ? (int16_t)0 : (int16_t)channel_slot;
    s_pool[idx].max_msgs = (int16_t)max_msgs;
    s_pool[idx].offset = (int32_t)offset_from_newest;
    s_pool[idx].expected_gen = expected_generation;
    s_pool[idx].out_msgs = msgs;
    s_pool[idx].total_stored = 0;
    s_pool[idx].out_generation = 0;

    int res = 0;
    uint32_t tot = 0, og = 0;
    esp_err_t err = common_end_ex(idx, gen, timeout_ms_local, &res, &tot, &og);
    if (out_total_stored) *out_total_stored = tot;
    if (out_generation) *out_generation = og;
    if (err != ESP_OK) return -1;
    if (res == -3) return -3;
    if (res < 0) return -1;
    return res;
}

int meshcore_storage_query_chat_page(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                     mc_message_t *msgs, int max_msgs, uint32_t offset_from_newest,
                                     uint32_t *out_total_stored, uint32_t timeout_ms)
{
    return meshcore_storage_query_chat_page_ex(is_dm, pub_key32, channel_slot, msgs, max_msgs,
                                               offset_from_newest, 0, out_total_stored, NULL, timeout_ms);
}

int meshcore_storage_load_msg_by_seq(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                     uint32_t seq, mc_message_t *out, uint32_t timeout_ms)
{
    if (!s_inited || !out || seq == 0) return 0;
    if (is_dm && !pub_key32) return 0;
    if (on_store_task()) {
        int r = load_by_seq_on_store(is_dm, pub_key32, channel_slot, seq);
        if (r != 1) return 0;
        if (copy_recs_to_msg_staging(1, 1) != 1) return 0;
        memcpy(out, &s_load_staging[0], sizeof(*out));
        return 1;
    }

    uint16_t gen = 0;
    uint32_t tms = timeout_ms ? timeout_ms : CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
    int idx = common_slot_acquire(MC_STORAGE_CMD_LOAD_BY_SEQ, &gen, tms);
    if (idx < 0) return 0;
    s_pool[idx].is_dm = is_dm ? 1 : 0;
    s_pool[idx].channel_slot = (int16_t)channel_slot;
    s_pool[idx].lrs_arg = seq;
    if (pub_key32) memcpy(s_pool[idx].pub_key, pub_key32, 32);
    s_pool[idx].out_msgs = out;
    int res = 0;
    esp_err_t err = common_end(idx, gen, tms, &res);
    if (err != ESP_OK || res != 1) return 0;
    return 1;
}

esp_err_t meshcore_storage_mark_chat_read_key(bool is_dm, const uint8_t pub_key32[32], uint8_t channel_slot,
                                              bool all, uint32_t last_read_seq, uint32_t timeout_ms)
{
    if (!s_inited || !s_storage_mutex) return ESP_ERR_INVALID_STATE;
    if (is_dm && !pub_key32) return ESP_ERR_INVALID_ARG;
    uint32_t tms = timeout_ms ? timeout_ms : CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;

    if (on_store_task()) {
        return mark_chat_read_on_store(is_dm, pub_key32, channel_slot, all, last_read_seq);
    }

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_MARK_READ, &gen, tms);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    s_pool[idx].is_dm = is_dm ? 1 : 0;
    s_pool[idx].channel_slot = (int16_t)channel_slot;
    s_pool[idx].mark_all = all ? 1 : 0;
    s_pool[idx].lrs_arg = last_read_seq;
    if (pub_key32) memcpy(s_pool[idx].pub_key, pub_key32, 32);
    return common_end(idx, gen, tms, NULL);
}

void meshcore_storage_read_seqs_snapshot(uint32_t *out_c_lrs_by_pos, uint32_t out_ch_lrs_by_slot[8])
{
    if (!s_storage_mutex) return;
    xSemaphoreTake(s_storage_mutex, ms_to_ticks_ceil(500));
    if (out_c_lrs_by_pos && s_contacts) {
        for (int i = 0; i < s_contact_count; i++) {
            mc_contact_t *c = &s_contacts[i];
            if (s_caux[i].fmt_v2 && s_caux[i].extra_valid) out_c_lrs_by_pos[i] = s_caux[i].ex.last_read_seq;
            else if (c->total_msgs == 0 || c->unread_count == 0) out_c_lrs_by_pos[i] = c->total_msgs ? (uint32_t)c->total_msgs : 0u;
            else {
                uint32_t l = c->last_read_msg_index;
                if (l > (uint32_t)c->total_msgs - 1u) l = (uint32_t)c->total_msgs - 1u;
                out_c_lrs_by_pos[i] = l + 1u;
            }
        }
    }
    if (out_ch_lrs_by_slot) {
        for (int i = 0; i < s_channel_count; i++) {
            uint8_t slot = s_channels[i].index;
            mc_channel_t *ch = &s_channels[i];
            uint32_t v = 0;
            if (slot < MC_STORE_MAX_CHANNELS && s_chaux[slot].fmt_v2 && s_chaux[slot].extra_valid) v = s_chaux[slot].ex.last_read_seq;
            else if (ch->total_msgs == 0 || ch->unread_count == 0) v = ch->total_msgs ? (uint32_t)ch->total_msgs : 0u;
            else {
                uint32_t l = ch->last_read_msg_index;
                if (l > (uint32_t)ch->total_msgs - 1u) l = (uint32_t)ch->total_msgs - 1u;
                v = l + 1u;
            }
            if (slot < 8) out_ch_lrs_by_slot[slot] = v;
        }
    }
    xSemaphoreGive(s_storage_mutex);
}

esp_err_t meshcore_storage_update_message_status(const uint8_t pub_key32[32], uint8_t channel_slot, bool is_dm,
                                                 uint64_t record_uid, uint32_t seq, uint8_t new_status)
{
    if (!s_inited || !s_storage_mutex || new_status > MC_MSG_STATUS_FAILED) return ESP_ERR_INVALID_ARG;
    if (is_dm && !pub_key32) return ESP_ERR_INVALID_ARG;
    uint32_t tms = CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;

    if (on_store_task()) {
        char path[MC_STORE_PATH_MAX];
        if (find_chat_pos_and_path_on_store(is_dm, pub_key32, NULL, channel_slot, path, sizeof(path)) < 0) {
            return ESP_ERR_NOT_FOUND;
        }
        int rc = update_msg_status_on_store(path, record_uid, seq, new_status, 0, NULL);
        if (rc == MC_STORE_OK) return ESP_OK;
        return (rc == MC_STORE_ERR_NOT_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_UPDATE_MSG_STATUS, &gen, tms);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    s_pool[idx].is_dm = is_dm ? 1 : 0;
    s_pool[idx].channel_slot = (int16_t)channel_slot;
    if (pub_key32) memcpy(s_pool[idx].pub_key, pub_key32, 32);
    s_pool[idx].rec_uid = record_uid;
    s_pool[idx].lrs_arg = seq;
    s_pool[idx].status = new_status;
    return common_end(idx, gen, tms, NULL);
}

static int restore_one_chat_from_v1bak_on_store(const char *path)
{
    char v1bak[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".v1bak", v1bak, sizeof(v1bak)) != 0) return -1;
    if (!mc_fs_file_exists(fs_ctx(), v1bak)) return 0; /* нет .v1bak — не трогаем */

    /* Переносим текущий v2 основной в .v2rbak (не удаляем) и копируем проверенный .v1bak на место main */
    char hold[MC_STORE_PATH_MAX];
    if (mc_fs_path_suffix(path, ".v2rbak", hold, sizeof(hold)) != 0) return -1;
    bool had_main = mc_fs_file_exists(fs_ctx(), path);
    if (had_main) {
        if (mc_fs_file_exists(fs_ctx(), hold)) mc_fs_remove_file(fs_ctx(), hold);
        if (mc_fs_rename_path(fs_ctx(), path, hold) != 0) return -1;
    }
    if (mc_fs_copy_verified(fs_ctx(), v1bak, path, NULL, NULL) != MC_STORE_OK) {
        if (had_main) mc_fs_rename_path(fs_ctx(), hold, path);
        return -1;
    }
    if (s_v2_cache) mc_v2_cache_invalidate_path(s_v2_cache, fs_ctx(), path);
    return 1;
}

int meshcore_storage_restore_all_from_v1bak(void)
{
    if (!s_inited || !s_storage_mutex) return -1;
    if (!on_store_task()) {
        uint16_t gen = 0;
        uint32_t tms = CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
        int idx = common_slot_acquire(MC_STORAGE_CMD_RESTORE_V1BAK, &gen, tms);
        if (idx < 0) return -1;
        int res = -1;
        esp_err_t err = common_end(idx, gen, tms, &res);
        return (err == ESP_OK) ? res : -1;
    }

    s_migrate_v2_runtime = false;
    s_meta_v2_format = false; /* для отката на старую прошивку метаданные тоже пишем в v1 layout */
    int restored = 0;
    int errs = 0;

    for (int i = 0; i < s_contact_count; i++) {
        char path[MC_STORE_PATH_MAX];
        contact_msg_path(&s_contacts[i], path, sizeof(path));
        int r = restore_one_chat_from_v1bak_on_store(path);
        if (r < 0) errs++;
        else restored += r;
    }
    for (int i = 0; i < s_channel_count; i++) {
        char path[MC_STORE_PATH_MAX];
        channel_msg_path(s_channels[i].index, path, sizeof(path));
        int r = restore_one_chat_from_v1bak_on_store(path);
        if (r < 0) errs++;
        else restored += r;
    }
    /* Перечитываем v1 счётчики с диска в RAM и пишем метаданные v1 атомарно */
    if (s_v2_cache) {
        for (int si = 0; si < MC_V2_INDEX_CACHE_HARD_MAX; si++) s_v2_cache->slots[si].loaded = false;
    }
    load_contacts_ex(NULL);
    load_channels_ex(NULL);
    s_meta_v2_format = false;
    s_meta_dirty_contacts = true;
    s_meta_dirty_channels = true;
    save_contacts_now();
    save_channels_now();
    if (errs > 0) ESP_LOGE(TAG, "restore from .v1bak completed with errors=%d (restored=%d)", errs, restored);
    else ESP_LOGW(TAG, "restore from .v1bak OK: restored=%d chats (v1 meta+history restored, .v1bak kept)", restored);
    return (errs > 0) ? -1 : restored;
}

void meshcore_storage_set_v2_migration_runtime(bool enable)
{
    s_migrate_v2_runtime = enable;
}

bool meshcore_storage_get_v2_migration_runtime(void)
{
    return s_migrate_v2_runtime;
}

esp_err_t meshcore_storage_flush_barrier(uint32_t timeout_ms)
{
    if (!s_inited || !s_storage_queue) return ESP_ERR_INVALID_STATE;
    if (!mc_sd_power_is_mounted()) return ESP_ERR_INVALID_STATE;
    if (s_save_timer) esp_timer_stop(s_save_timer);
    s_save_pending = false;
    uint32_t tms = timeout_ms ? timeout_ms : CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;

    if (on_store_task()) {
        esp_err_t e1 = save_contacts_now();
        esp_err_t e2 = save_channels_now();
        save_identity_now();
        finish_evict_deleting(e1);
        if (e1 != ESP_OK || e2 != ESP_OK || s_meta_dirty_contacts || s_meta_dirty_channels ||
            s_fs_ctx.store_error_latch == MC_FS_LATCH_DEGRADED_SD) return ESP_FAIL;
        mc_fs_latch_clear(fs_ctx());
        return ESP_OK;
    }

    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_FLUSH_ALL, &gen, tms);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    return common_end(idx, gen, tms, NULL);
}


/* ---- Этап 5: реализация неблокирующих заданий storage_task ---- */

esp_err_t meshcore_storage_mount_sd(uint32_t timeout_ms)
{
    if (!s_storage_queue || !s_storage_task_handle || !s_pool_mutex) return ESP_ERR_INVALID_STATE;
    uint32_t tms = timeout_ms ? timeout_ms : (uint32_t)CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
    if (on_store_task()) {
        esp_err_t e = mc_sd_power_mount();
        if (e == ESP_OK) {
            mc_fs_latch_clear(fs_ctx());
            store_init_fs_on_store_task();
        }
        return e;
    }
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_MOUNT_SD, &gen, tms);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    return common_end(idx, gen, tms, NULL);
}

esp_err_t meshcore_storage_unmount_sd(bool power_off_vo4, uint32_t timeout_ms)
{
    if (!s_storage_queue || !s_storage_task_handle || !s_pool_mutex) return ESP_ERR_INVALID_STATE;
    uint32_t tms = timeout_ms ? timeout_ms : (uint32_t)CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS;
    if (on_store_task()) {
        if (mc_sd_power_is_mounted()) (void)flush_dirty_meta_now();
        return mc_sd_power_unmount_ex(power_off_vo4);
    }
    uint16_t gen = 0;
    int idx = common_slot_acquire(MC_STORAGE_CMD_UNMOUNT_SD, &gen, tms);
    if (idx < 0) return ESP_ERR_TIMEOUT;
    s_pool[idx].lrs_arg = power_off_vo4 ? 1u : 0u;
    return common_end(idx, gen, tms, NULL);
}

void meshcore_storage_core_retention_set_busy(bool busy)
{
    s_retention_busy = busy;
}

static bool async_submit_common_slot(int idx, uint16_t gen, mc_store_async_handle_t *out_h)
{
    if (!s_storage_queue || !out_h) {
        common_slot_force_free(idx, gen);
        return false;
    }
    mc_storage_desc_t d = { (uint16_t)idx, gen };
    if (xQueueSend(s_storage_queue, &d, 0) != pdTRUE) {
        common_slot_force_free(idx, gen);
        MC_DIAG_INC(storage_queue_full_rejections);
        return false;
    }
    out_h->index = (int16_t)idx;
    out_h->gen = gen;
    out_h->is_batch = 0;
    out_h->active = 1;
    return true;
}

static int async_acquire_simple(mc_storage_cmd_t cmd, uint16_t *out_gen)
{
    if (!out_gen || !s_pool) return -1;
    uint16_t gen = 0;
    int idx = common_slot_acquire(cmd, &gen, 0);
    if (idx < 0) return -1;
    *out_gen = gen;
    return idx;
}

bool meshcore_storage_async_append_outgoing(mc_store_async_handle_t *out_h, bool is_dm,
                                            const uint8_t pub_key32[32], const uint8_t prefix6[6],
                                            uint8_t channel_slot, const char *text, uint8_t status,
                                            uint32_t timestamp, uint32_t request_id)
{
    if (!text) return false;
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_APPEND_OUTGOING, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));

    size_t raw_tlen = strnlen(text, MC_STORE_MAX_MSG_TEXT - 1u);
    size_t safe_tlen = utf8_safe_prefix_len_n(text, raw_tlen);
    if (safe_tlen > MC_STORE_MAX_MSG_TEXT - 1u) safe_tlen = MC_STORE_MAX_MSG_TEXT - 1u;

    mc_store_slot_t *s = &s_pool[idx];
    s->is_dm = is_dm ? 1 : 0;
    if (pub_key32) {
        memcpy(s->pub_key, pub_key32, MC_STORE_PUB_KEY_LEN);
        s->has_full_pub_key = 1;
    }
    if (prefix6) memcpy(s->pub_key_prefix, prefix6, MC_STORE_PUBKEY_PREFIX_LEN);
    else if (pub_key32) memcpy(s->pub_key_prefix, pub_key32, MC_STORE_PUBKEY_PREFIX_LEN);
    s->channel_slot = (int16_t)channel_slot;
    s->status = status;
    s->timestamp = timestamp;
    s->request_id = request_id;
    s->text_len = (uint8_t)safe_tlen;
    if (safe_tlen > 0) memcpy(s->data, text, safe_tlen);

    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_update_status(mc_store_async_handle_t *out_h, bool is_dm,
                                          const uint8_t pub_key32[32], uint8_t channel_slot,
                                          uint64_t record_uid, uint32_t seq, uint8_t new_status, uint8_t reason)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_UPDATE_MSG_STATUS, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    mc_store_slot_t *s = &s_pool[idx];
    s->is_dm = is_dm ? 1 : 0;
    s->channel_slot = (int16_t)channel_slot;
    if (pub_key32) memcpy(s->pub_key, pub_key32, 32);
    s->rec_uid = record_uid;
    s->lrs_arg = seq;
    s->status = new_status;
    s->reason = reason;
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_mark_read(mc_store_async_handle_t *out_h, bool is_dm,
                                      const uint8_t pub_key32[32], uint8_t channel_slot,
                                      bool all, uint32_t last_read_seq)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_MARK_READ, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    mc_store_slot_t *s = &s_pool[idx];
    s->is_dm = is_dm ? 1 : 0;
    s->channel_slot = (int16_t)channel_slot;
    s->mark_all = all ? 1 : 0;
    s->lrs_arg = last_read_seq;
    if (pub_key32) memcpy(s->pub_key, pub_key32, 32);
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_clear_chat(mc_store_async_handle_t *out_h, bool is_dm,
                                       const uint8_t pub_key32[32], uint8_t channel_slot)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_CLEAR_CHAT, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    mc_store_slot_t *s = &s_pool[idx];
    if (is_dm) {
        if (!pub_key32) { common_slot_force_free(idx, s->generation); return false; }
        s->contact_idx = -2;
        memcpy(s->pub_key, pub_key32, 32);
        s->channel_slot = 0;
    } else {
        s->contact_idx = -1;
        s->channel_slot = channel_slot;
    }
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_remove_contact(mc_store_async_handle_t *out_h, const uint8_t pub_key32[32])
{
    if (!pub_key32) return false;
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_REMOVE_CONTACT, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    s_pool[idx].contact_idx = -2;
    memcpy(s_pool[idx].pub_key, pub_key32, 32);
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_remove_channel(mc_store_async_handle_t *out_h, uint8_t channel_slot)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_REMOVE_CHANNEL, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    s_pool[idx].channel_slot = (int16_t)channel_slot;
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_clear_contacts(mc_store_async_handle_t *out_h)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_CLEAR_CONTACTS, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_save_channels(mc_store_async_handle_t *out_h)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_SAVE_CHANNELS, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_save_identity(mc_store_async_handle_t *out_h)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_SAVE_IDENTITY, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_async_clean_retention(mc_store_async_handle_t *out_h, uint8_t channel_slot, uint32_t cutoff_ts)
{
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_CLEAN_RETENTION, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    s_pool[idx].channel_slot = (uint8_t)channel_slot;
    s_pool[idx].cutoff_ts = cutoff_ts;
    return async_submit_common_slot(idx, gen, out_h);
}

bool meshcore_storage_batch_submit_async(int index, uint16_t generation)
{
    if (!s_batch_pool || index < 0 || index >= MC_BATCH_POOL_SIZE || !s_storage_queue) return false;
    mc_storage_desc_t d = { (uint16_t)(MC_BATCH_DESC_FLAG | (uint16_t)index), generation };
    if (xQueueSend(s_storage_queue, &d, 0) != pdTRUE) {
        meshcore_storage_batch_free(index, generation);
        MC_DIAG_INC(storage_queue_full_rejections);
        return false;
    }
    return true;
}

int meshcore_storage_async_poll(mc_store_async_handle_t *h, mc_async_store_result_t *out_res)
{
    if (!h || !h->active || !s_pool_mutex) return -1;
    if (xSemaphoreTake(s_pool_mutex, 0) != pdTRUE) return 0;

    if (h->is_batch) {
        if (h->index < 0 || h->index >= MC_BATCH_POOL_SIZE) {
            xSemaphoreGive(s_pool_mutex);
            return -1;
        }
        mc_batch_slot_t *b = &s_batch_pool[h->index];
        if (b->generation != h->gen || b->state == MC_SLOT_FREE) {
            xSemaphoreGive(s_pool_mutex);
            h->active = 0;
            return -1;
        }
        if (b->state != MC_SLOT_DONE) {
            xSemaphoreGive(s_pool_mutex);
            return 0;
        }
        if (out_res) {
            memset(out_res, 0, sizeof(*out_res));
            out_res->commit_bytes = b->commit_bytes;
            out_res->commit_items = b->commit_items;
            out_res->store_err = b->store_err;
            out_res->msg_count = b->msg_count;
            out_res->err = (b->store_err != 0) ? ESP_FAIL : ESP_OK;
        }
        xSemaphoreTake(b->done_sem, 0);
        b->state = MC_SLOT_FREE;
        xSemaphoreGive(s_pool_mutex);
        h->active = 0;
        return 1;
    }

    if (h->index < 0 || h->index >= MC_STORE_POOL_SIZE) {
        xSemaphoreGive(s_pool_mutex);
        return -1;
    }
    mc_store_slot_t *s = &s_pool[h->index];
    if (s->generation != h->gen || s->state == MC_SLOT_FREE) {
        xSemaphoreGive(s_pool_mutex);
        h->active = 0;
        return -1;
    }
    if (s->state != MC_SLOT_DONE) {
        xSemaphoreGive(s_pool_mutex);
        return 0;
    }
    if (out_res) {
        memset(out_res, 0, sizeof(*out_res));
        out_res->err = s->err;
        out_res->result = s->result;
        out_res->out_seq = s->out_seq;
        out_res->rec_uid = s->rec_uid;
        out_res->out_total = s->total_stored;
        out_res->out_generation = s->out_generation;
    }
    xSemaphoreTake(s->done_sem, 0);
    s->state = MC_SLOT_FREE;
    xSemaphoreGive(s_pool_mutex);
    h->active = 0;
    return 1;
}

void meshcore_storage_async_cancel(mc_store_async_handle_t *h)
{
    if (!h || !h->active || !s_pool_mutex) return;
    if (xSemaphoreTake(s_pool_mutex, 0) != pdTRUE) return;

    if (h->is_batch) {
        if (h->index >= 0 && h->index < MC_BATCH_POOL_SIZE) {
            mc_batch_slot_t *b = &s_batch_pool[h->index];
            if (b->generation == h->gen) {
                if (b->state == MC_SLOT_IN_USE) b->state = MC_SLOT_ABANDONED_WAIT_DONE;
                else if (b->state == MC_SLOT_DONE) {
                    xSemaphoreTake(b->done_sem, 0);
                    b->state = MC_SLOT_FREE;
                }
            }
        }
    } else if (h->index >= 0 && h->index < MC_STORE_POOL_SIZE) {
        mc_store_slot_t *s = &s_pool[h->index];
        if (s->generation == h->gen && s->state != MC_SLOT_FREE) {
            if (s->state == MC_SLOT_DONE) {
                xSemaphoreTake(s->done_sem, 0);
                s->state = MC_SLOT_FREE;
            } else if (s->state == MC_SLOT_IN_USE) {
                s->state = MC_SLOT_ABANDONED_WAIT_DONE;
            }
        }
    }
    xSemaphoreGive(s_pool_mutex);
    h->active = 0;
}

bool meshcore_storage_async_load_by_seq(mc_store_async_handle_t *out_h, bool is_dm,
                                         const uint8_t pub_key32[32], uint8_t channel_slot,
                                         uint32_t seq, mc_message_t *out_msg_buf)
{
    if (!out_msg_buf) return false;
    uint16_t gen = 0;
    int idx = async_acquire_simple(MC_STORAGE_CMD_LOAD_BY_SEQ, &gen);
    if (idx < 0) return false;
    memset(out_h, 0, sizeof(*out_h));
    memset(out_msg_buf, 0, sizeof(mc_message_t));
    mc_store_slot_t *s = &s_pool[idx];
    s->is_dm = is_dm ? 1 : 0;
    s->channel_slot = (int16_t)channel_slot;
    if (pub_key32) memcpy(s->pub_key, pub_key32, 32);
    s->lrs_arg = seq;
    s->out_msgs = out_msg_buf;
    return async_submit_common_slot(idx, gen, out_h);
}
