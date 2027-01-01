#pragma once

/*
 * Этап 6 шаг 1 (R10, P1–P4): единый координатор ухода в deep sleep.
 * Блокирует ТОЛЬКО вызывающий поток (координатор сна / main). Никаких vTaskSuspend/vTaskResume:
 * mc_core_task, mc_store и gateway продолжают работать кооперативно до самого esp_deep_sleep_start().
 *
 * Порядок:
 *  QUIESCING (стоп новых фоновых jobs и клиентских команд -> BUSY_QUIESCING, подсветка off если UI был)
 *  -> TX quiesce (auto-sleep отменяется при активной TX; по кнопке бюджет до MESHOK_SLEEP_TX_QUIESCE_TIMEOUT_MS,
 *     остаток неотправленных PENDING -> FAILED(REBOOT_OR_SLEEP) на SD)
 *  -> полный P3-дренаж FRAM+RAM БЕЗ общего лимита времени и числа окон (пока hp_core_active == 1;
 *     кнопка во время quiesce отменяет сон) либо P4 остаток при RETRY_STORAGE после ограниченных попыток
 *  -> LP_CMD_DUMP_DONE через mc_lp_gateway и ожидание command == LP_CMD_NONE
 *  -> FLUSH_BARRIER на store + проверка sticky store_error_latch (bounded timeout)
 *  -> UNMOUNT_SD строго на storage_task с реальным esp_err_t (P4 ограниченные повторы; при сбое VO4 не выключается)
 *  -> проверка кнопки до фазы -> при hp_core_active==1 очистка wakeup_reason + fence -> esp_sleep_enable_ulp_wakeup
 *     (и timer wakeup для P4 backoff при необходимости) -> hp_core_active = 0 + fence
 *  -> финальная контрольная проверка ТОЛЬКО на чтение: при кнопке возврат hp_core_active=1 + fence, сброс флагов,
 *     повторный mount SD и возврат в ACTIVE_USER; иначе НЕ трогать флаги и вызвать esp_deep_sleep_start().
 */

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MC_SLEEP_RES_NONE = 0,
    MC_SLEEP_RES_ABORT_BUTTON,        /* сон отменён нажатием SLEEP (нажатие потреблено, устройство бодрствует в ACTIVE_USER) */
    MC_SLEEP_RES_ABORT_AUTO_TX_BUSY,  /* auto-sleep отклонён из-за активной/неотправленной пользовательской TX */
    MC_SLEEP_RES_PREP_ERROR           /* безопасная ошибка подготовки — устройство остаётся бодрствовать в ACTIVE_USER */
} mc_sleep_result_t;

typedef struct {
    mc_sleep_result_t result;
    bool ui_was_awake;
    bool p4_drain_leftover;      /* дренаж завершён по P4 RETRY_STORAGE, незаписанный хвост остался в LP */
    int drain_items;             /* закоммичено элементов при P3-дренажe (>=0) */
    esp_err_t flush_err;
    esp_err_t unmount_err;
    uint32_t tx_quiesce_ms;
    uint32_t total_prep_ms;
} mc_sleep_report_t;

/* req_flags:
 *   бит 0 (MC_SLEEP_FLAG_AUTO) — auto-sleep по бездействию (не стартует при активной пользовательской TX)
 *   иначе — принудительный сон по кнопке SLEEP / плановый возврат headless ко сну.
 * timer_wakeup_us == 0 — источник timer wakeup выключается (всегда доступен ULP wakeup по кнопке/событиям LP).
 * timer_wakeup_us  > 0 — дополнительно разрешается таймер пробуждения (используется P4 backoff сервисных попыток).
 * Возвращает ESP_OK, если устройство вернулось к бодрствованию (и заполняет out_report), либо код ошибки. */
#define MC_SLEEP_FLAG_AUTO 0x01u
#define MC_SLEEP_FLAG_HEADLESS 0x02u
#define MC_SLEEP_FLAG_SKIP_DRAIN 0x04u /* P4 раннее сервисное wake внутри backoff: уход обратно в сон без повторного дренажа */

esp_err_t mc_sleep_coordinate_deep_sleep(uint32_t req_flags, uint64_t timer_wakeup_us,
                                        mc_sleep_report_t *out_report);

/* P4 backoff сервисных попыток при неисправной SD (хранится в NVS; пишется только при смене состояния).
 * Кнопка SLEEP никогда не блокируется backoff. Максимальный интервал — 15 мин (900 с). */
#define MC_P4_BACKOFF_MAX_SEC 900u
uint32_t mc_sleep_p4_backoff_streak(void);
/* Возвращает оставшиеся секунды до следующей сервисной попытки (0 = можно пробовать сейчас). */
uint32_t mc_sleep_p4_backoff_remaining_s(uint32_t now_ts);
/* Фиксирует неудачу хранения в сервисной сессии, возвращает задержку следующей попытки в секундах. */
uint32_t mc_sleep_p4_note_failure(uint32_t now_ts);
/* Сбрасывает серию неудач после успешного сохранения на исправную SD. */
void mc_sleep_p4_note_success(void);

#ifdef __cplusplus
}
#endif
