/* mc_client_backend.h — внутренний интерфейс backend'а meshcore_client (legacy на этапе 2, core на этапе 5). */
#pragma once

#include "meshcore_client.h"
#include "mc_client_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MC_CMD_NONE = 0,
    MC_CMD_SEND_DM,
    MC_CMD_SEND_CHANNEL,
    MC_CMD_SEND_ADVERT,
    MC_CMD_RETRY_MSG,
    MC_CMD_SET_NAME,
    MC_CMD_SET_LORA,
    MC_CMD_SET_HASH_SIZE,
    MC_CMD_SET_AUTO_ADD,
    MC_CMD_SET_PROMISC,
    MC_CMD_SET_FLOOD_SCOPE,
    MC_CMD_ADD_REGION,
    MC_CMD_REMOVE_REGION,
    MC_CMD_SET_CONTACT_FAV,
    MC_CMD_REMOVE_CONTACT,
    MC_CMD_REMOVE_CONTACTS,
    MC_CMD_CLEAR_CONTACTS,
    MC_CMD_UPSERT_CHANNEL,
    MC_CMD_REMOVE_CHANNEL,
    MC_CMD_SET_CHANNEL_SCOPE,
    MC_CMD_SET_CHANNEL_RETENTION,
    MC_CMD_MARK_READ,
    MC_CMD_MARK_READ_UPTO,
    MC_CMD_CLEAR_CHAT
} mc_cmd_type_t;

#define MC_CLIENT_CMD_CHUNK 32

typedef struct {
    mc_cmd_type_t type;
    uint32_t request_id;
    uint8_t  sub_index;
    uint32_t open_gen;
    uint16_t part_idx;
    uint16_t part_total;    /* >1 только у порций remove_contacts */
    union {
        struct { mc_contact_id_t to; char text[MC_CLIENT_MAX_TEXT]; } send_dm;
        struct { uint8_t slot; char text[MC_CLIENT_MAX_TEXT]; } send_channel;
        struct { mc_chat_key_t chat; uint32_t seq; } retry_msg;
        struct { char name[MC_CLIENT_MAX_NAME]; } set_name;
        struct { mc_lora_client_cfg_t cfg; } set_lora;
        struct { uint8_t size; } set_hash;
        struct { uint8_t mode; } set_auto_add;
        struct { uint8_t enable; } set_promisc;
        struct { char scope[MC_CLIENT_SCOPE_NAME_LEN]; } set_scope;
        struct { char name[MC_CLIENT_SCOPE_NAME_LEN]; } region_name;
        struct { mc_contact_id_t id; uint8_t favorite; } contact_fav;
        struct { mc_contact_id_t id; } remove_contact;
        struct { uint16_t count; mc_contact_id_t ids[MC_CLIENT_CMD_CHUNK]; } remove_contacts;
        struct { uint8_t slot_or_auto; uint8_t psk_len; char name[MC_CLIENT_MAX_NAME]; uint8_t psk[32]; } upsert_channel;
        struct { uint8_t slot; } remove_channel;
        struct { uint8_t slot; char scope[MC_CLIENT_SCOPE_NAME_LEN]; } channel_scope;
        struct { uint8_t slot; uint32_t retention_sec; } channel_retention;
        struct { mc_chat_key_t chat; uint32_t last_read_seq; } mark_read;
        struct { mc_chat_key_t chat; } clear_chat;
    } u;
} mc_client_cmd_t;

typedef struct {
    esp_err_t (*ensure_init)(void);

    esp_err_t (*get_identity)(mc_identity_view_t *out);
    esp_err_t (*get_settings)(mc_settings_view_t *out);
    esp_err_t (*get_status)(mc_status_view_t *out);
    esp_err_t (*get_summary)(mc_summary_view_t *out);
    esp_err_t (*get_contacts)(const mc_contact_filter_t *filter, mc_contact_view_t *out,
                              uint16_t max_count, uint16_t *out_total, uint32_t *out_gen);
    esp_err_t (*get_channels)(mc_channel_view_t *out, uint8_t max_count, uint8_t *out_count);
    esp_err_t (*get_regions)(char (*out)[MC_CLIENT_REGION_SIZE], uint8_t max_count, uint8_t *out_count);
    esp_err_t (*lookup_name_by_prefix)(const uint8_t prefix6[6], char *out_name, size_t out_size,
                                       bool *out_ambiguous);
    uint32_t  (*get_unix_time)(void);

    esp_err_t (*submit_query)(const mc_query_job_t *job);
    esp_err_t (*submit_cmd)(const mc_client_cmd_t *cmd);
} mc_client_backend_ops_t;

const mc_client_backend_ops_t *mc_client_active_backend(void);

/* Атомарная постановка multi-key удаления одним request_id (реализуется активным backend'ом). */
esp_err_t mc_client_backend_remove_contacts(mc_client_t *c, const mc_contact_id_t *ids,
                                            uint16_t count, uint32_t *out_request_id);

/* Выдача уникального request_id (не 0). */
uint32_t mc_client_alloc_request_id(void);

/* Публикация событий (вызывается также из legacy storage/TX хуков — только фиксированный POD, неблокирующая). */
void mc_client_publish_event(const mc_event_t *ev);
void mc_client_publish_event_to(uint8_t sub_index, uint32_t open_gen, const mc_event_t *ev);

/* Реализация query-пула (mc_client_core_query_begin_exec/end_exec/sweep_all) объявлена в mc_client_core.h. */

#ifdef __cplusplus
}
#endif
