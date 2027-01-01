#pragma once

/*
 * Этап 5 шаги 5.3–5.6: единый сервис meshcore_core (mc_core_task).
 * Неблокирующий цикл: команды UI (фиксированный POD пул), транзакционные окна LP RX_PEEK/COMMIT/ABORT
 * через mc_lp_gateway, приоритетная TX-очередь с тикетами LP и таблицей ожидаемых ACK,
 * статусы исходящих через неблокирующие слоты storage_task, режимы работы и P3-дренаж.
 * Запускается строго вместо legacy drain_task/deferred_task при CONFIG_MESHOK_MC_CORE_V2=y.
 */

#include <stdint.h>
#include <stdbool.h>

#include "esp_err.h"
#include "mc_client_backend.h"
#include "mc_core_logic.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t mc_core_service_start(bool headless_boot);
bool mc_core_service_is_running(void);
mc_core_mode_t mc_core_service_get_mode(void);
void mc_core_service_post_mode_event(mc_core_mode_ev_t ev);

/* Неблокирующая постановка команды клиента в сервис (копия в PSRAM пуле, без ожидания выполнения). */
esp_err_t mc_core_service_submit_cmd(const mc_client_cmd_t *cmd);
esp_err_t mc_core_service_submit_cmd_batch(const mc_client_cmd_t *cmds, uint16_t n);

/* Полный P3-дренаж LP (FRAM+RAM) через mc_core_task. Блокирует вызывающий поток (main/sleep), НЕ mc_core_task.
 * timeout_ms == 0 — без общего лимита времени сессии (P3); при исчерпании P4 retries возвращает <0.
 * Возвращает число закоммиченных элементов (>=0) или отрицательный код ошибки. */
int mc_core_service_drain_full_sync(uint32_t timeout_ms);

uint32_t mc_core_service_stack_hwm_bytes(void);

typedef struct {
    uint32_t mode;
    uint32_t rx_window_open;
    uint32_t rx_commits_ok;
    uint32_t rx_aborts;
    uint32_t lp_peek_starts;
    uint32_t tx_radio_ok;
    uint32_t tx_radio_fail;
    uint32_t tx_attempts_total;
    uint32_t acks_matched;
    uint32_t unknown_acks;
    uint32_t store_timeouts;
    uint32_t max_loop_gap_ms;
    uint32_t p3_full_drains;
    uint32_t active_tx_items;
    uint32_t waiting_ack_items;
} mc_core_service_stats_t;

void mc_core_service_get_stats(mc_core_service_stats_t *out);

/* Этап 6 кооперативный quiesce сна (R10, без vTaskSuspend). */
void mc_core_service_begin_quiesce(bool auto_sleep);
void mc_core_service_end_quiesce(bool user_mode);
void mc_core_service_abort_unsent_for_sleep(void);
void mc_core_service_get_quiesce_state(uint32_t *out_unsent, uint32_t *out_radio_busy, uint32_t *out_status_writes);
void mc_core_service_reset_max_gap(void);

/* Неблокирующие тестовые точки для on-target приёмки (T12 и т.п.) — только в MC_TEST_FAULTS сборке. */
#define MC_CORE_TEST_PT_PEEK_COPIED  1
#define MC_CORE_TEST_PT_STORE_DONE   2
#define MC_CORE_TEST_PT_COMMIT_DONE  3

#if CONFIG_MESHOK_MC_TEST_FAULTS
typedef void (*mc_core_test_hook_fn)(int point_code, void *ud);
void mc_core_service_set_test_hook(mc_core_test_hook_fn cb, void *ud);
/* Тестовая заморозка mc_core_task в указанной контрольной точке (только тестовые сборки; point=0 снять). */
void mc_core_service_test_freeze_at_point(int point);
void mc_core_service_test_disarm_freeze(void);
int mc_core_service_test_get_reached_point(void);
void mc_core_service_test_set_rx_hold(bool hold);
bool mc_core_service_test_rx_idle(void);
#endif

#ifdef __cplusplus
}
#endif
