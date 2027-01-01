/*
 * meshcore_client.h — единственный публичный C-интерфейс MeshCore для UI и приложений.
 *
 * Модель использования:
 *  - UI открывает клиента через mc_client_open(), вызывает быстрые синхронные RAM-снимки
 *    и асинхронные команды/query, а события разгребает через mc_client_poll_event()
 *    из своего LVGL-таймера. Никаких callback во внутреннем контексте задач сервиса.
 *  - Возврат публичных функций — esp_err_t (на этапе постановки в очередь это код ошибки
 *    самой постановки). Итог операции и точный код mc_client_err_t приходят в событиях
 *    RequestCompleted / MessageStored / MessageStatusChanged и в meta query-страницы.
 *  - request_id всегда != 0 в пределах HP-загрузки и уникален среди активных запросов.
 */
#pragma once

#include "meshcore_types.h"

#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
#ifndef MC_CLIENT_HOST_ESP_ERR
#define MC_CLIENT_HOST_ESP_ERR
typedef int32_t esp_err_t;
#define ESP_OK                  0
#define ESP_FAIL                -1
#define ESP_ERR_NO_MEM          0x101
#define ESP_ERR_INVALID_ARG     0x102
#define ESP_ERR_INVALID_STATE   0x103
#define ESP_ERR_NOT_FOUND       0x105
#define ESP_ERR_NOT_SUPPORTED   0x106
#define ESP_ERR_TIMEOUT         0x107
#endif
#endif

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mc_client mc_client_t;

#define MC_CLIENT_DEFAULT_EVENT_QUEUE_LEN  32
#define MC_CLIENT_MAX_SUBSCRIBERS          4
#define MC_CLIENT_QUERY_SLOTS              4

typedef struct {
    uint16_t event_queue_len;    /* 0 => MC_CLIENT_DEFAULT_EVENT_QUEUE_LEN */
    uint16_t _reserved;
    uint32_t query_timeout_ms;   /* 0 => дефолтный лимит ожидания worker (например 15000 мс) */
} mc_client_config_t;

/* Преобразование кодов ошибок на границе API.
 * Для кодов без уникального стандартного esp_err_t используется диапазон 0x6D000+code,
 * поэтому mc_client_err_from_esp(mc_client_err_to_esp(c)) == c для любого mc_client_err_t. */
#define MC_CLIENT_ESP_ERR_BASE 0x6D000
esp_err_t      mc_client_err_to_esp(mc_client_err_t code);
mc_client_err_t mc_client_err_from_esp(esp_err_t err);

/* Жизненный цикл клиента и события. close() синхронно отключает подписку:
 * после его возврата ни один фоновый поток больше не запишет в очередь клиента.
 * poll_event и close вызываются из одной задачи-владельца (например LVGL task, из lv_timer). */
esp_err_t mc_client_open(mc_client_t **out, const mc_client_config_t *cfg);
esp_err_t mc_client_close(mc_client_t *client);
bool      mc_client_poll_event(mc_client_t *client, mc_event_t *ev, uint32_t timeout_ms);

/* Быстрые RAM-снимки (копии значений, без SD). */
esp_err_t mc_client_get_identity(mc_client_t *c, mc_identity_view_t *out);
esp_err_t mc_client_get_settings(mc_client_t *c, mc_settings_view_t *out);
esp_err_t mc_client_get_status(mc_client_t *c, mc_status_view_t *out);
esp_err_t mc_client_get_summary(mc_client_t *c, mc_summary_view_t *out);
esp_err_t mc_client_get_contacts(mc_client_t *c, const mc_contact_filter_t *filter,
                                 mc_contact_view_t *out, uint16_t max_count,
                                 uint16_t *out_total, uint32_t *out_generation);
esp_err_t mc_client_get_channels(mc_client_t *c, mc_channel_view_t *out,
                                 uint8_t max_count, uint8_t *out_count);
esp_err_t mc_client_get_regions(mc_client_t *c, char (*out)[MC_CLIENT_REGION_SIZE],
                                uint8_t max_count, uint8_t *out_count);
esp_err_t mc_client_lookup_name_by_prefix(mc_client_t *c, const uint8_t prefix6[6],
                                          char *out_name, size_t out_size,
                                          bool *out_ambiguous);
uint32_t  mc_client_get_unix_time(mc_client_t *c);

/* Асинхронное чтение истории с диска (не блокирует LVGL на SD):
 * query → событие MC_EV_MESSAGES_PAGE_READY → take_messages_page.
 * take копирует готовый слот и освобождает его; для страницы с code != OK тоже освобождает
 * слот и возвращает соответствующий esp_err_t. Если max_count меньше meta.count, слот
 * остаётся READY и возвращается ESP_ERR_INVALID_ARG (можно повторить take с большим буфером).
 * Страница возвращается в хронологическом порядке (от старых к новым). */
esp_err_t mc_client_query_messages_page(mc_client_t *c, mc_chat_key_t chat,
                                        const mc_page_params_t *page, uint32_t *out_request_id);
esp_err_t mc_client_take_messages_page(mc_client_t *c, uint32_t request_id,
                                       mc_message_view_t *out, uint16_t max_count,
                                       mc_page_result_meta_t *out_meta);
esp_err_t mc_client_cancel_query(mc_client_t *c, uint32_t request_id);

/* Отправка: req_id выдаётся при постановке в очередь сервиса, реальный исход приходит событиями. */
esp_err_t mc_client_send_contact_message(mc_client_t *c, mc_contact_id_t to,
                                         const char *utf8_text, uint32_t *out_request_id);
esp_err_t mc_client_send_channel_message(mc_client_t *c, uint8_t channel_slot,
                                         const char *utf8_text, uint32_t *out_request_id);
esp_err_t mc_client_send_advert(mc_client_t *c, uint32_t *out_request_id);
esp_err_t mc_client_retry_failed_message(mc_client_t *c, mc_chat_key_t chat,
                                         uint32_t seq, uint32_t *out_request_id);

/* Настройки протокола/радио — побочные эффекты (LP, NVS, SD, channel hashes, scope key) внутри сервиса. */
esp_err_t mc_client_set_identity_name(mc_client_t *c, const char *name, uint32_t *out_request_id);
esp_err_t mc_client_set_lora_config(mc_client_t *c, const mc_lora_client_cfg_t *cfg, uint32_t *out_request_id);
esp_err_t mc_client_set_hash_size(mc_client_t *c, uint8_t size_1_to_3, uint32_t *out_request_id);
esp_err_t mc_client_set_auto_add_mode(mc_client_t *c, uint8_t mode, uint32_t *out_request_id);
esp_err_t mc_client_set_promisc(mc_client_t *c, bool enable, uint32_t *out_request_id);
esp_err_t mc_client_set_flood_scope(mc_client_t *c, const char *region_or_star, uint32_t *out_request_id);
esp_err_t mc_client_add_region(mc_client_t *c, const char *bare_name, uint32_t *out_request_id);
esp_err_t mc_client_remove_region(mc_client_t *c, const char *bare_name, uint32_t *out_request_id);

/* Контакты — только полные pub_key[32]. */
esp_err_t mc_client_set_contact_favorite(mc_client_t *c, mc_contact_id_t id, bool favorite, uint32_t *out_request_id);
esp_err_t mc_client_remove_contact(mc_client_t *c, mc_contact_id_t id, uint32_t *out_request_id);
esp_err_t mc_client_remove_contacts(mc_client_t *c, const mc_contact_id_t *ids, uint16_t count, uint32_t *out_request_id);
/* Вызывается только после явного подтверждения пользователя в UI. */
esp_err_t mc_client_clear_contacts(mc_client_t *c, uint32_t *out_request_id);

/* Каналы. При MC_CHANNEL_SLOT_AUTO выбранный сервисом slot возвращается в RequestCompleted.slot (has_slot=1). */
esp_err_t mc_client_upsert_channel(mc_client_t *c, uint8_t channel_slot_or_auto,
                                   const char *name, const uint8_t *psk, uint8_t psk_len,
                                   uint32_t *out_request_id);
esp_err_t mc_client_remove_channel(mc_client_t *c, uint8_t channel_slot, uint32_t *out_request_id);
esp_err_t mc_client_set_channel_scope(mc_client_t *c, uint8_t channel_slot,
                                      const char *scope_name_or_empty_or_star, uint32_t *out_request_id);
esp_err_t mc_client_set_channel_retention(mc_client_t *c, uint8_t channel_slot,
                                          uint32_t retention_sec, uint32_t *out_request_id);

/* Чтение и очистка истории. */
esp_err_t mc_client_mark_chat_read(mc_client_t *c, mc_chat_key_t chat, uint32_t *out_request_id);
esp_err_t mc_client_mark_chat_read_upto(mc_client_t *c, mc_chat_key_t chat, uint32_t last_read_seq, uint32_t *out_request_id);
esp_err_t mc_client_clear_chat_history(mc_client_t *c, mc_chat_key_t chat, uint32_t *out_request_id);

#ifdef __cplusplus
}
#endif
