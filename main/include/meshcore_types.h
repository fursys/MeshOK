/*
 * meshcore_types.h — публичные типы и DTO клиентского API MeshCore.
 *
 * Чистый самодостаточный C header: не включает LVGL, FreeRTOS, ESP-IDF или
 * внутренние заголовки хранилища/meshcore_shared.h. Все view-структуры — значения
 * и массивы фиксированной длины, без внутренних указателей, приватного ключа и PSK.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
#define MC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define MC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define MC_CLIENT_PUB_KEY_SIZE       32
#define MC_CLIENT_PRV_KEY_SIZE       64  /* только внутренние структуры; в DTO не выносится */
#define MC_CLIENT_PREFIX_LEN         6
#define MC_CLIENT_MAX_NAME           32
#define MC_CLIENT_MAX_TEXT           161
#define MC_CLIENT_MAX_PATH           64
#define MC_CLIENT_SCOPE_NAME_LEN     31
#define MC_CLIENT_REGION_SIZE        MC_CLIENT_SCOPE_NAME_LEN
#define MC_CLIENT_MAX_CHANNELS       40
#define MC_CLIENT_MAX_KNOWN_REGIONS  32
#define MC_CLIENT_MAX_PAGE_SIZE      50
#define MC_CHANNEL_SLOT_AUTO         0xFF
#define MC_CLIENT_CONTACT_TYPE_ANY   0xFF

/* Значения совпадают с meshcore_shared.h / meshcore_storage.h (сверяются static_assert в адаптере). */
#ifndef MC_CONTACT_CHAT
#define MC_CONTACT_CHAT       1
#define MC_CONTACT_REPEATER   2
#define MC_CONTACT_ROOM       3
#define MC_CONTACT_SENSOR     4
#endif

#ifndef MC_CONTACT_FLAG_FAVORITE
#define MC_CONTACT_FLAG_FAVORITE 0x01
#endif

#ifndef MC_MSG_STATUS_OK
#define MC_MSG_STATUS_OK        0
#define MC_MSG_STATUS_PENDING   1
#define MC_MSG_STATUS_SENT      2
#define MC_MSG_STATUS_DELIVERED 3
#define MC_MSG_STATUS_FAILED    4
#endif

/* Причины статуса FAILED (mc_message_view_t.reason). 1 используется legacy как сбой TX;
 * 2 исторически занято в store под salvage-флаг — не переназначать без синхронизации.
 * Отдельный guard: meshcore_storage.h уже определяет MC_MSG_STATUS_* раньше включения этого заголовка. */
#ifndef MC_MSG_REASON_NONE
#define MC_MSG_REASON_NONE            0
#define MC_MSG_REASON_TX_FAIL         1
#define MC_MSG_REASON_NO_ACK          3
#define MC_MSG_REASON_TIMEOUT         4
#define MC_MSG_REASON_REBOOT_OR_SLEEP 5
#endif

#ifndef MC_AUTO_ADD_NONE
#define MC_AUTO_ADD_NONE       0
#define MC_AUTO_ADD_ALL        1
#define MC_AUTO_ADD_REPEATERS  2
#define MC_AUTO_ADD_CHAT       3
#endif

typedef enum {
    MC_CLIENT_OK                  = 0,
    MC_CLIENT_ERR_INVALID_ARG     = 1,
    MC_CLIENT_ERR_NOT_FOUND       = 2,
    MC_CLIENT_ERR_TIMEOUT         = 3,
    MC_CLIENT_ERR_QUEUE_FULL      = 4,
    MC_CLIENT_ERR_BUSY_QUIESCING  = 5,
    MC_CLIENT_ERR_STORAGE_UNAVAILABLE = 6,
    MC_CLIENT_ERR_STORAGE_FULL    = 7,
    MC_CLIENT_ERR_CURSOR_STALE    = 8,
    MC_CLIENT_ERR_UNSUPPORTED     = 9,
    MC_CLIENT_ERR_INTERNAL        = 10
} mc_client_err_t;

typedef struct { uint8_t pub_key[MC_CLIENT_PUB_KEY_SIZE]; } mc_contact_id_t;
typedef struct { uint8_t slot; } mc_channel_id_t;

typedef enum { MC_CHAT_DM = 1, MC_CHAT_CHANNEL = 2 } mc_chat_kind_t;

typedef struct {
    mc_chat_kind_t kind;
    union { mc_contact_id_t contact; uint8_t channel_slot; } u;
} mc_chat_key_t;

static inline mc_chat_key_t mc_chat_key_dm(const uint8_t pub_key[MC_CLIENT_PUB_KEY_SIZE])
{
    mc_chat_key_t r;
    r.kind = MC_CHAT_DM;
    for (int i = 0; i < MC_CLIENT_PUB_KEY_SIZE; i++) r.u.contact.pub_key[i] = pub_key ? pub_key[i] : 0;
    return r;
}

static inline mc_chat_key_t mc_chat_key_channel(uint8_t channel_slot)
{
    mc_chat_key_t r;
    r.kind = MC_CHAT_CHANNEL;
    r.u.channel_slot = channel_slot;
    return r;
}

static inline bool mc_chat_key_equal(const mc_chat_key_t *a, const mc_chat_key_t *b)
{
    if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == MC_CHAT_DM) {
        uint8_t diff = 0;
        for (int i = 0; i < MC_CLIENT_PUB_KEY_SIZE; i++) diff |= (uint8_t)(a->u.contact.pub_key[i] ^ b->u.contact.pub_key[i]);
        return diff == 0;
    }
    if (a->kind == MC_CHAT_CHANNEL) return a->u.channel_slot == b->u.channel_slot;
    return false;
}

typedef struct {
    uint32_t offset_from_newest;   /* 0 = страница самых новых сообщений */
    uint16_t limit;                /* 1..MC_CLIENT_MAX_PAGE_SIZE */
    uint32_t expected_generation;  /* 0 на первом запросе; далее generation из meta */
} mc_page_params_t;

typedef struct {
    int32_t  code;          /* mc_client_err_t */
    uint16_t count;         /* фактически скопировано сообщений */
    uint32_t total_stored;  /* текущее число сохранённых записей в чате */
    uint32_t generation;    /* генерация состава истории чата */
} mc_page_result_meta_t;

typedef struct {
    uint8_t contact_type;     /* 0 или MC_CLIENT_CONTACT_TYPE_ANY = любой тип, иначе MC_CONTACT_* */
    uint8_t only_favorites;
    uint8_t only_unread;
    uint8_t _reserved;
    char    name_substr[MC_CLIENT_MAX_NAME]; /* необязательная подстрока (пусто = без фильтра по имени) */
} mc_contact_filter_t;

typedef struct {
    char    name[MC_CLIENT_MAX_NAME];
    uint8_t pub_key[MC_CLIENT_PUB_KEY_SIZE];
    uint8_t pub_key_prefix[MC_CLIENT_PREFIX_LEN];
    uint8_t identity_hash;
} mc_identity_view_t;

typedef struct {
    uint32_t frequency_hz;
    uint8_t  spreading_factor;
    uint8_t  bandwidth;
    uint8_t  coding_rate;
    uint16_t preamble_length;
    uint8_t  sync_word;
    int8_t   tx_power;
} __attribute__((packed)) mc_lora_client_cfg_t;

typedef struct {
    mc_lora_client_cfg_t lora;
    uint8_t hash_size;        /* 1..3 */
    uint8_t auto_add_mode;    /* MC_AUTO_ADD_* */
    uint8_t promisc;
    uint8_t flood_scope_active;
    char    flood_scope_name[MC_CLIENT_SCOPE_NAME_LEN];
} mc_settings_view_t;

typedef struct {
    uint8_t  lp_initialized;
    uint8_t  promisc;
    uint8_t  sx1262_error;
    uint8_t  lp_sx_mode;
    uint8_t  sd_mounted;
    uint8_t  storage_ready;
    uint16_t rx_packet_count;
    uint16_t rx_crc_errors;
    uint16_t filtered_count;
    uint16_t rx_dropped;
    uint16_t buf_msg_count;     /* deprecated (0): используйте fram_msg_count и уровень буферов */
    uint16_t fram_msg_count;
    uint16_t lp_last_irq;
    uint16_t lp_ack_sent;
    uint16_t lp_ack_fail;
    uint32_t lp_wakeup_count;
    uint32_t max_drain_count;
    uint32_t unix_time;
} mc_status_view_t;

typedef struct {
    uint16_t contact_count;
    uint16_t channel_count;
    uint32_t total_unread;
} mc_summary_view_t;

typedef struct {
    mc_contact_id_t id;                       /* полный pub_key[32] */
    uint8_t  pub_key_prefix[MC_CLIENT_PREFIX_LEN];
    char     name[MC_CLIENT_MAX_NAME];
    uint8_t  type;
    uint8_t  flags;
    uint8_t  favorite;
    int8_t   path_length;
    int8_t   last_snr;
    uint32_t last_seen;
    uint16_t message_count;                   /* legacy: total_msgs */
    uint16_t unread_count;
    uint32_t last_read_seq;                   /* seq с 1; 0 = не прочитано ни одного */
} mc_contact_view_t;

typedef struct {
    uint8_t  slot;                            /* устойчивый channel index (0..39), не позиция массива */
    uint8_t  hash;                            /* SHA256(PSK)[0] */
    char     name[MC_CLIENT_MAX_NAME];
    uint16_t message_count;
    uint16_t unread_count;
    uint32_t last_read_seq;
    uint32_t retention_sec;
    char     scope[MC_CLIENT_SCOPE_NAME_LEN];           /* "" = default, "*" = unscoped, "#name" */
    char     effective_scope[MC_CLIENT_SCOPE_NAME_LEN]; /* готовая подпись эффективного scope */
} mc_channel_view_t;

typedef struct {
    mc_chat_key_t chat_key;
    uint32_t timestamp;
    uint32_t seq;                             /* монотонный seq с 1 (legacy = msg_index + 1) */
    uint64_t record_uid;                      /* 0 в legacy v1, ненулевой в формате v2 */
    uint8_t  is_outgoing;
    uint8_t  status;                          /* MC_MSG_STATUS_* */
    uint8_t  reason;                          /* код причины ошибки/неопределённости */
    int8_t   snr;
    uint8_t  path_len_enc;
    char     sender_name[MC_CLIENT_MAX_NAME];
    char     text[MC_CLIENT_MAX_TEXT];
    uint8_t  path_bytes[MC_CLIENT_MAX_PATH];
} mc_message_view_t;

/* ---- События (никакого текста/объектов UI — только ключи, ID, счётчики, статусы) ---- */

typedef enum {
    MC_EV_NONE = 0,
    MC_EV_RESYNC_REQUIRED = 1,
    MC_EV_CONTACTS_CHANGED = 2,
    MC_EV_CHANNELS_CHANGED = 3,
    MC_EV_MESSAGE_STORED = 4,
    MC_EV_MESSAGE_STATUS_CHANGED = 5,
    MC_EV_REQUEST_COMPLETED = 6,
    MC_EV_MESSAGES_PAGE_READY = 7,
    MC_EV_SUMMARY_CHANGED = 8,
    MC_EV_RADIO_STATUS_CHANGED = 9,
    MC_EV_STORAGE_HEALTH_CHANGED = 10
} mc_event_type_t;

typedef struct {
    uint32_t event_seq;   /* монотонный sequence подписки; пропуски = потерянные при overflow события */
    uint16_t type;        /* mc_event_type_t */
    uint16_t flags;
} mc_event_hdr_t;

typedef struct {
    uint32_t generation;
    mc_contact_id_t contact_id; /* pub_key нулевой, если событие общее */
    uint8_t  reason;            /* 1 = new, 0 = updated */
} mc_ev_contacts_changed_t;

typedef struct {
    uint32_t generation;
    uint8_t  slot;
} mc_ev_channels_changed_t;

typedef struct {
    mc_chat_key_t chat_key;
    uint32_t seq;
    uint64_t record_uid;
    uint32_t request_id;
} mc_ev_message_stored_t;

typedef struct {
    mc_chat_key_t chat_key;
    uint32_t seq;
    uint8_t  status;          /* MC_MSG_STATUS_* */
    uint8_t  reason;
    uint32_t request_id;
} mc_ev_message_status_t;

typedef struct {
    uint32_t request_id;
    int32_t  code;            /* mc_client_err_t */
    int32_t  detail;          /* подробности (например errno/status storage) */
    uint8_t  slot;            /* назначенный слот (upsert_channel и т.п.) */
    uint8_t  has_slot;        /* 1, если slot валиден */
} mc_ev_request_completed_t;

typedef struct {
    uint32_t request_id;
    int32_t  code;            /* mc_client_err_t */
    uint16_t count;
    uint32_t total_stored;
    uint32_t generation;
} mc_ev_messages_page_ready_t;

typedef struct {
    uint32_t total_unread;
    uint16_t contact_count;
    uint16_t channel_count;
} mc_ev_summary_changed_t;

typedef struct {
    uint16_t rx_packet_count;
    uint8_t  sx1262_error;
    uint8_t  lp_initialized;
} mc_ev_radio_status_t;

typedef struct {
    int32_t code;
    uint8_t mounted;
    uint8_t degraded;
} mc_ev_storage_health_t;

typedef struct {
    mc_event_hdr_t hdr;
    union {
        mc_ev_contacts_changed_t       contacts_changed;
        mc_ev_channels_changed_t       channels_changed;
        mc_ev_message_stored_t         message_stored;
        mc_ev_message_status_t         message_status;
        mc_ev_request_completed_t      request_completed;
        mc_ev_messages_page_ready_t    messages_page_ready;
        mc_ev_summary_changed_t        summary_changed;
        mc_ev_radio_status_t           radio_status;
        mc_ev_storage_health_t         storage_health;
    } u;
} mc_event_t;

MC_STATIC_ASSERT(sizeof(mc_contact_id_t) == 32, "mc_contact_id_t size");
MC_STATIC_ASSERT(sizeof(mc_chat_key_t) == 36, "mc_chat_key_t size");
MC_STATIC_ASSERT(offsetof(mc_chat_key_t, u) == 4, "mc_chat_key_t u offset");
MC_STATIC_ASSERT(sizeof(mc_page_params_t) == 12, "mc_page_params_t size");
MC_STATIC_ASSERT(sizeof(mc_page_result_meta_t) == 16, "mc_page_result_meta_t size");
MC_STATIC_ASSERT(sizeof(mc_identity_view_t) == 71, "identity view has no prv_key");
MC_STATIC_ASSERT(sizeof(mc_lora_client_cfg_t) == 11, "lora client cfg size");
MC_STATIC_ASSERT(offsetof(mc_lora_client_cfg_t, preamble_length) == 7, "lora cfg preamble offset");
MC_STATIC_ASSERT(sizeof(mc_status_view_t) == 36, "mc_status_view_t size");
MC_STATIC_ASSERT(sizeof(mc_summary_view_t) == 8, "mc_summary_view_t size");
MC_STATIC_ASSERT(sizeof(mc_message_view_t) <= 384, "mc_message_view_t bounded");
MC_STATIC_ASSERT(sizeof(mc_event_hdr_t) == 8, "mc_event_hdr_t size");
MC_STATIC_ASSERT(offsetof(mc_event_t, u) == 8, "mc_event_t union offset");
MC_STATIC_ASSERT(sizeof(mc_event_t) >= 64 && sizeof(mc_event_t) <= 128, "mc_event_t target 64..128");
MC_STATIC_ASSERT(offsetof(mc_ev_message_stored_t, record_uid) >= 36, "message_stored record_uid offset");

#ifdef __cplusplus
}
#endif
