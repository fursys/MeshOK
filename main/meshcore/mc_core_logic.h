#pragma once

/*
 * Этап 5 шаги 5.3–5.5: чистые автоматы домена `mc_core_task` (без FreeRTOS/ESP/LVGL/stdio).
 * Виртуальное время `now_ms` (uint64_t) передаётся параметром — на плате берётся esp_timer/монотонные мс,
 * в host-тестах двигается вручную без реального ожидания. Никаких блокировок радио или SD внутри модуля.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "meshcore_client.h"
#include "meshcore_types.h"
#include "mc_protocol.h"
#include "mc_ring_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Решения по уровню LP-буферов (НЕ по buf_msg_count!) ---- */
static inline bool mc_core_ram_has_data(uint16_t head, uint16_t tail)
{
    return head != tail;
}

static inline bool mc_core_lp_has_pending(uint8_t fram_pending_drain, uint16_t fram_msg_count,
                                          uint16_t head, uint16_t tail)
{
    return (fram_pending_drain != 0 || fram_msg_count > 0) || mc_core_ram_has_data(head, tail);
}

/* Разбор окна (поток mc_buf_entry_hdr_t + raw) в массив записей. Возвращает число полных валидных записей. */
typedef struct {
    uint16_t wire_bytes;   /* MC_BUF_ENTRY_HDR_SIZE + eh.len */
    uint16_t raw_off;      /* смещение raw-пакета внутри window_buf */
    uint8_t raw_len;
    int8_t snr;
    uint64_t entry_ts64;   /* 64-битный entry_timestamp из заголовка записи LP */
} mc_win_rec_info_t;

uint16_t mc_core_parse_window_records(const uint8_t *win, uint16_t data_len, uint16_t expected_msgs,
                                      mc_win_rec_info_t *out_recs, uint16_t max_recs);

/* Outcome для каждого элемента окна при подсчёте commit-префикса */
typedef enum {
    MC_WIN_OUT_STORE = 0, /* идёт в файловую партию store */
    MC_WIN_OUT_SKIP  = 1  /* классифицирован как пропуск (P8) — коммитится без записи в store */
} mc_win_out_kind_t;

/*
 * Вычисляет непрерывный коммит-префикс в байтах и элементах:
 * идём по элементам окна подряд: SKIP входит сразу; STORE входит только если его порядковый номер
 * среди STORE-элементов < processed_store_items (число успешно обработанных store первых элементов партии,
 * включая найденные на диске дубли already_present). На первом необработанном STORE (ошибка RETRY_STORAGE
 * или отказ записи) суммирование прекращается (последующие SKIP тоже не коммитятся!).
 * Заполняет *out_commit_bytes и *out_commit_items; возвращает 0 (или -1 при некорректных аргументах).
 */
int mc_core_compute_commit_prefix(const mc_win_rec_info_t *recs, uint16_t rec_count,
                                  const uint8_t *outcome /* mc_win_out_kind_t */, uint16_t total_store_items,
                                  uint16_t processed_store_items,
                                  uint16_t *out_commit_bytes, uint16_t *out_commit_items);

/* ---- Конечный автомат режимов сервиса (шаг 5.3) — чистый переход без побочных эффектов ---- */
typedef enum {
    MC_CORE_MODE_BOOT = 0,
    MC_CORE_MODE_HEADLESS_MAINT = 1,
    MC_CORE_MODE_ACTIVE_USER = 2,
    MC_CORE_MODE_QUIESCING_SLEEP = 3
} mc_core_mode_t;

typedef enum {
    MC_CORE_MEV_NONE = 0,
    MC_CORE_MEV_BOOT_USER,          /* холодный старт с пользователем/UI */
    MC_CORE_MEV_BOOT_SERVICE,       /* сервисное пробуждение без пользователя */
    MC_CORE_MEV_SLEEP_BUTTON,       /* кнопка сна (P1/P2: пробуждение или отмена quiescing до размонтирования SD) */
    MC_CORE_MEV_DRAIN_QUIET_OK,     /* LP FRAM+RAM полностью пусты и тихое окно P3 достигнуто */
    MC_CORE_MEV_USER_ACTIVITY,      /* активность пользователя во время QUIESCING_SLEEP */
    MC_CORE_MEV_SLEEP_PREP_FAILED,  /* подготовка ко сну отменена до ухода HP в deep sleep */
    MC_CORE_MEV_SLEEP_BEGIN         /* переход ACTIVE_USER/HEADLESS_MAINT -> QUIESCING_SLEEP по команде координатора сна */
} mc_core_mode_ev_t;

mc_core_mode_t mc_core_mode_transition(mc_core_mode_t cur, mc_core_mode_ev_t ev);

/* Решение о запуске retention (раздел 5.5): ни один параметр не является buf_msg_count. */
bool mc_core_retention_allowed(bool screen_awake, bool hp_active, uint8_t wakeup_reason,
                               uint16_t fram_msg_count, uint8_t fram_pending_drain,
                               uint16_t head, uint16_t tail, bool rx_window_open,
                               bool quiescing_or_sleeping);

/* ---- Автомат исходящего сообщения и автомат доставки DM (R7, R13, P6) ---- */

typedef enum {
    MC_TX_ST_FREE = 0,
    MC_TX_ST_STORE_PENDING, /* ждём запись исходящего PENDING в store */
    MC_TX_ST_QUEUED,        /* готов к постановке в радио-очередь (первая попытка или retry) */
    MC_TX_ST_RADIO,         /* передан неблокирующе в LP (mc_lp_tx_start ticket), ждём завершения */
    MC_TX_ST_WAIT_ACK,      /* TX_DONE получен, DM ждёт ACK до ack_deadline_ms */
    MC_TX_ST_TERMINAL       /* финальный статус достигнут — core освобождает слот после синка статуса */
} mc_tx_state_t;

/* Флаги событий, которые core должен применить наружу после вызова (возвращаемое значение uint32_t) */
typedef enum {
    MC_TEV_NONE          = 0,
    MC_TEV_EMIT_STORED   = 1u << 0, /* MessageStored (seq уже в item->store_seq) */
    MC_TEV_EMIT_REQ_OK   = 1u << 1, /* RequestCompleted OK для request_id */
    MC_TEV_EMIT_REQ_ERR  = 1u << 2, /* RequestCompleted ошибка (item->reason / rc) */
    MC_TEV_REQUEUE       = 1u << 3, /* поместить item обратно в TX-очередь (retry, без вытеснения других) */
    MC_TEV_STATUS_FLUSH  = 1u << 4, /* отправить UPDATE_STATUS в store для target_status */
    MC_TEV_FREE_READY    = 1u << 5, /* слот можно освобождать после этих событий */
    MC_TEV_EMIT_STATUS   = 1u << 6  /* MessageStatusChanged с подтверждённым статусом на SD */
} mc_tx_event_flag_t;

typedef struct {
    bool used;
    mc_tx_state_t state;
    uint32_t request_id;
    uint32_t store_seq;
    uint64_t record_uid;
    mc_chat_key_t chat_key;        /* DM: contact pub_key; CH: channel_slot */
    char text[MC_CLIENT_MAX_TEXT];
    uint32_t msg_ts;               /* один timestamp сообщения на все попытки */
    uint8_t attempt;               /* 0..MC_PROTO_DM_MAX_RETRIES */
    uint8_t reason;                /* MC_MSG_REASON_* */

    uint8_t target_status;         /* желаемый статус на SD */
    uint8_t synced_status;         /* подтверждённо записанный в store статус */
    bool status_dirty;             /* target != synced или reason обновлён */
    bool status_in_flight;         /* сейчас выполняется команда записи статуса в store */
    uint8_t status_attempts;      /* ограничение попыток записи одного статуса на SD */
    uint8_t status_writing;        /* какой статус сейчас пишется в store */
    uint8_t pending_reason_to_write;

    bool ack_armed;                /* ожидаем ACK текущей попытки (окно WAIT_ACK) */
    uint8_t expected_ack[4];
    uint64_t ack_deadline_ms;
    uint64_t radio_deadline_ms;
    uint32_t last_ack_timeout_ms;
    bool retries_enabled;
    uint8_t priority;              /* 0 = высокий/control, 1 = пользователь, 2 = фоновый advert */
} mc_tx_item_t;

/* Инициализация нового исходящего: ожидает запись PENDING в store. */
void mc_tx_item_start(mc_tx_item_t *it, mc_chat_key_t chat_key, const char *text, uint32_t timestamp,
                      uint32_t request_id, bool retries_enabled);

/* Вызывается после ответа store на запись начального PENDING. assigned_seq — реальный seq на диске. */
uint32_t mc_tx_item_on_initial_store_done(mc_tx_item_t *it, bool ok, uint32_t assigned_seq);

/* Сборка пакета текущей попытки через mc_protocol и расчёт expected_ack ДО шифрования (R13).
 * Для DM заполняет it->expected_ack; для канала считает пакет GRP_TXT. */
int mc_tx_item_build_packet(mc_tx_item_t *it, const mc_crypto_ops_t *ops, const uint8_t self_pub32[32],
                            const uint8_t self_prv64[64], const uint8_t dm_shared32[32],
                            uint8_t chan_hash, const uint8_t ch_psk32[32], const char *sender_name,
                            const uint8_t scope_key16[16], uint8_t path_hash_size,
                            uint8_t *out_pkt, uint16_t max_out, uint16_t *out_len);

/* Старт радио после успешного mc_lp_tx_start (неблокирующий ticket). */
void mc_tx_item_on_radio_started(mc_tx_item_t *it, uint64_t now_ms, uint64_t radio_watchdog_ms);

/* Ответ LP по ticket TX: ok=true — TX_DONE, false — FAIL/timeout. is_flood_route — тип маршрутизации пакета. */
uint32_t mc_tx_item_on_radio_done(mc_tx_item_t *it, bool ok, uint64_t now_ms,
                                  bool is_flood_route, uint32_t airtime_ms, uint8_t path_hash_count);

/* Таймер автомата (вызывается периодически, неблокирующе). */
uint32_t mc_tx_item_tick(mc_tx_item_t *it, uint64_t now_ms);

/* Запрос следующей записи статуса в store (если нужна и ни одна не в полёте). */
bool mc_tx_item_next_store_status(mc_tx_item_t *it, uint8_t *out_status, uint8_t *out_reason);
/* Применяет уже сопоставленный по таблице expected_ack входящий ACK (4 байта) к активному DM item. */
uint32_t mc_tx_item_on_matching_ack(mc_tx_item_t *it, uint64_t now_ms);

/* Ответ store на UPDATE_STATUS. */
uint32_t mc_tx_item_on_store_status_done(mc_tx_item_t *it, bool ok, uint8_t written_status, uint64_t now_ms);

/* P6 при принудительном сне: ещё не переданный в радио элемент (QUEUED) переводится в FAILED(REBOOT_OR_SLEEP)
 * с постановкой записи статуса на SD. Элементы RADIO/WAIT_ACK уже уходили в эфир и не трогаются. */
uint32_t mc_tx_item_abort_for_sleep(mc_tx_item_t *it);

/* ---- Таблица ожидаемых ACK (до 32 активных ожиданий) ---- */
#define MC_ACK_TABLE_MAX 32

typedef struct {
    bool used;
    uint8_t ack4[4];
    uint8_t item_slot;     /* индекс слота в массиве mc_tx_item_t у core */
    uint32_t seq;          /* store_seq сообщения (для сверки с курсором истории) */
    uint8_t attempt;
    uint64_t expire_ms;    /* когда запись ожидания перестаёт быть актуальной */
} mc_ack_entry_t;

typedef struct {
    mc_ack_entry_t entries[MC_ACK_TABLE_MAX];
} mc_ack_table_t;

void mc_ack_table_reset(mc_ack_table_t *t);
/* Добавляет (или заменяет совпадающий item_slot+attempt) ожидание с ограниченным сроком жизни expire_ms.
 * При полной таблице вытесняет самую старую запись (round-robin overwrite_oldest) и возвращает true. */
void mc_ack_table_add(mc_ack_table_t *t, const uint8_t ack4[4], uint8_t item_slot, uint32_t seq,
                      uint8_t attempt, uint64_t expire_ms);
/* Ищет непросроченную запись по 4-байтному хешу. Возвращает индекс в entries[] или -1. */
int mc_ack_table_find(mc_ack_table_t *t, const uint8_t ack4[4], uint64_t now_ms);
void mc_ack_table_remove(mc_ack_table_t *t, int idx);
void mc_ack_table_remove_for_item(mc_ack_table_t *t, uint8_t item_slot);

#ifdef __cplusplus
}
#endif
