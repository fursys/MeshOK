/* mc_client_core.h — внутреннее ядро таблицы подписок и пула query-слотов meshcore_client. */
#pragma once

#include "meshcore_client.h"
#include "mc_client_os.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MC_Q_FREE = 0,
    MC_Q_PENDING = 1,
    MC_Q_READY = 2,
    MC_Q_ABANDONED = 3
};

enum {
    MC_SUB_FREE = 0,
    MC_SUB_OPEN = 1,
    MC_SUB_CLOSING = 2
};

typedef struct {
    uint8_t state;
    uint32_t request_id;
    uint32_t use_tag;
    uint32_t submitted_ms;
    uint32_t timeout_ms;
    mc_page_result_meta_t meta;
    mc_message_view_t *items; /* выделяется один раз на слот подписчика (PSRAM) и не освобождается на close */
} mc_query_slot_t;

struct mc_client {
    uint8_t  sub_index;
    uint32_t open_gen;
    uint32_t query_timeout_ms;
};

typedef struct {
    uint8_t  sub_index;
    uint8_t  slot_idx;
    uint32_t open_gen;
    uint32_t use_tag;
    uint32_t request_id;
    mc_chat_key_t chat;
    mc_page_params_t page;
} mc_query_job_t;

typedef struct {
    uint8_t state;
    uint32_t event_seq;
    bool overflow_pending;
    mc_os_mutex_t *mu;
    mc_os_queue_t *q;
    mc_client_t *owner;
    uint32_t open_gen;
    mc_query_slot_t qslots[MC_CLIENT_QUERY_SLOTS];
} mc_sub_slot_t;

esp_err_t mc_client_core_open(mc_client_t **out, const mc_client_config_t *cfg);
esp_err_t mc_client_core_close(mc_client_t *client);
bool      mc_client_core_poll_event(mc_client_t *client, mc_event_t *ev, uint32_t timeout_ms);

void      mc_client_core_publish_all(const mc_event_t *ev);
void      mc_client_core_publish_to(uint8_t sub_index, uint32_t open_gen, const mc_event_t *ev);
bool      mc_client_core_query_begin_exec(const mc_query_job_t *job, mc_message_view_t **out_items, uint16_t *out_capacity);
void      mc_client_core_query_end_exec(const mc_query_job_t *job, const mc_page_result_meta_t *meta);
void      mc_client_core_query_sweep_all(void);

esp_err_t mc_client_core_query_alloc(mc_client_t *client, mc_chat_key_t chat,
                                     const mc_page_params_t *page, uint32_t request_id,
                                     mc_query_job_t *out_job);
esp_err_t mc_client_core_query_abort(const mc_query_job_t *job);
esp_err_t mc_client_core_take_page(mc_client_t *client, uint32_t request_id,
                                   mc_message_view_t *out, uint16_t max_count,
                                   mc_page_result_meta_t *out_meta);
esp_err_t mc_client_core_cancel_query(mc_client_t *client, uint32_t request_id);

/* Диагностика для smoke/host-тестов: число сейчас открытых подписок. */
int       mc_client_core_open_count(void);

#ifdef __cplusplus
}
#endif
