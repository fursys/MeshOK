#pragma once

/*
 * Этап 5 шаг 5.1: единый LP gateway для HP.
 * Только этот модуль (и исключительно test-only путь внутри него) пишет meshcore_shared.command,
 * tx_packet, tx_result, lp_acl_cmd_*, rx_commit_bytes и управляет dump_state при командах LP.
 *
 * Неблокирующие функции (*_start, mc_lp_poll) никогда не вызывают vTaskDelay и используют try-lock
 * mutex: при занятости mutex или LP команды возвращают ESP_ERR_INVALID_STATE (для poll — MC_LP_POLL_PENDING).
 * Bounded *_sync обёртки предназначены только для legacy/платформенных потоков (Settings, main.cpp, selftest);
 * mc_core_task использует только *_start / mc_lp_poll.
 */

#include <stdint.h>
#include <stdbool.h>
#include <time.h>

#include "esp_err.h"
#include "sdkconfig.h"
#include "meshcore_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t mc_lp_ticket_t; /* 0 — невалидный тикет */

typedef enum {
    MC_LP_POLL_NOT_FOUND = -1,
    MC_LP_POLL_PENDING   = 0,
    MC_LP_POLL_DONE      = 1
} mc_lp_poll_rc_t;

typedef enum {
    MC_LP_TICKET_OK      = 0,
    MC_LP_TICKET_FAIL    = 1,
    MC_LP_TICKET_TIMEOUT = 2
} mc_lp_ticket_status_t;

typedef struct {
    mc_lp_ticket_status_t status;
    uint8_t  cmd;             /* LP_CMD_* */
    uint8_t  tx_result;       /* TX_RESULT_* */
    uint8_t  acl_result;      /* LP_ACL_RESULT_* */
    uint8_t  dump_state;      /* DUMP_STATE_* */
    uint8_t  sx_err;          /* sx1262_error на момент завершения */
    uint8_t  lp_initialized;
    uint16_t dump_data_len;
    uint16_t dump_msg_count;
    uint16_t rx_diag_flags;
    uint16_t rx_commit_bytes; /* обратный статус для MC_TEST */
    uint8_t  tx_resp[32];      /* снимок tx_packet[0..32] при завершении команды (для MC_TEST) */
    uint32_t elapsed_ms;
} mc_lp_result_t;

void mc_lp_gateway_early_init(void);

/* Единый командный mutex gateway (рекурсивный FreeRTOS mutex). Для legacy/отладки, не для mc_core_task. */
uint32_t mc_lp_gw_lock(uint32_t timeout_ms);
void mc_lp_gw_unlock(void);

/* Указатель на shared RAM LP (не даёт права писать command напрямую). */
meshcore_shared_t *mc_lp_gw_shared(void);

/* ---- Неблокирующие операции с тикетами ---- */
esp_err_t mc_lp_tx_start(const uint8_t *data, uint8_t len, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_rx_peek_start(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_rx_commit_start(uint16_t commit_bytes, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_rx_abort_start(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_reconfig_start(const mc_lora_config_t *cfg, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_acl_write_async(uint16_t slot, const uint8_t pub_key32[32], const uint8_t enc_secret32[32],
                                mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_acl_delete_async(uint16_t slot, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);
esp_err_t mc_lp_drain_done_async(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms);

/* Опрос завершения без блокировки. При возврате MC_LP_POLL_DONE результат снимается с тикета (одно конечное чтение). */
int mc_lp_poll(mc_lp_ticket_t ticket, mc_lp_result_t *out_res);

/* Копирование окна в dst после MC_LP_POLL_DONE для RX_PEEK (dump_state==READY).
 * Под mutex ставит dump_state = DUMP_STATE_CONSUMED, содержимое dump_buffer НЕ меняет (его проверяет LP на COMMIT). */
esp_err_t mc_lp_rx_window_copy(uint8_t *dst, uint16_t dst_cap, uint16_t *out_len, uint16_t *out_msgs, uint16_t *out_flags, uint8_t out_head32[32]);

/* Bounded синхронные обёртки (только legacy/платформенные потоки; внутри vTaskDelay в вызывающем потоке). */
esp_err_t mc_lp_gw_tx_sync(const uint8_t *data, uint8_t len, uint32_t timeout_ms);
esp_err_t mc_lp_gw_reconfig_sync(const mc_lora_config_t *cfg, uint32_t timeout_ms);
esp_err_t mc_lp_gw_reconfig_checked_sync(const mc_lora_config_t *cfg, uint32_t timeout_ms);
esp_err_t mc_lp_gw_acl_write_sync(uint16_t slot, const uint8_t pub32[32], const uint8_t enc32[32], uint32_t timeout_ms);
esp_err_t mc_lp_gw_acl_delete_sync(uint16_t slot, uint32_t timeout_ms);
esp_err_t mc_lp_gw_drain_done_sync(uint32_t timeout_ms);
esp_err_t mc_lp_gw_simple_cmd_sync(uint8_t cmd, uint16_t commit_bytes, uint32_t timeout_ms, uint16_t *out_flags);
esp_err_t mc_lp_gw_rx_peek_copy_sync(uint8_t *dst, uint16_t dst_cap, uint16_t *out_len, uint16_t *out_msgs, uint16_t *out_flags, uint8_t out_head32[32], uint32_t timeout_ms);

/* Сброс зависшей команды — вызывается только штатным LP watchdog перед ulp_lp_core_run(). */
void mc_lp_gw_watchdog_reset_cmd(void);

/* ---- Этап 6 шаг 4: фазовое владение флагами сна через RISC-V fence rw,rw ----
 * Пока hp_core_active==1: LP пишет только sleep_button_pending; после hp_core_active=0 HP больше
 * не пишет wakeup_reason/sleep_button_pending и не шлёт команды LP. */
void mc_lp_gw_hp_phase_set_active(void);          /* hp_core_active = 1 + fence (wakeup_reason не трогает) */
void mc_lp_gw_hp_clear_flags_while_active(void);  /* при hp_core_active==1: sleep_button_pending=0, wakeup_reason=NONE + fence */
bool mc_lp_gw_hp_consume_button_pending(void);    /* при hp_core_active==1: сбросить и вернуть sleep_button_pending (иначе false) */
esp_err_t mc_lp_gw_wait_command_idle(uint32_t timeout_ms); /* ждёт LP command == LP_CMD_NONE под gateway mutex, ничего не пишет */
esp_err_t mc_lp_gw_sleep_handoff_pre_ulp(uint32_t timeout_ms); /* ждёт command==NONE, затем при hp_core_active==1 пишет wakeup_reason=NONE + fence (hp_core_active остаётся 1) */
void mc_lp_gw_sleep_handoff_commit(void);         /* вызывается ПОСЛЕ esp_sleep_enable_ulp_wakeup: hp_core_active = 0 + fence */
bool mc_lp_gw_sleep_post_handoff_button_read(void); /* ТОЛЬКО чтение + fence: sleep_button_pending || wakeup_reason==SLEEP_BUTTON */

#if CONFIG_MESHOK_MC_TEST_FAULTS
/* Выполнение test-only команды LP_CMD_MC_TEST с подготовкой tx_packet внутри mutex. */
void mc_lp_gw_test_set_tx_fail(bool fail);
void mc_lp_gw_test_inject_stuck_cmd(uint8_t cmd);
esp_err_t mc_lp_gw_mc_test_sync(uint8_t sub, uint8_t p1, const uint8_t *data, uint16_t data_len,
                                uint32_t timeout_ms, uint16_t *out_u16, int32_t *out_i32,
                                uint8_t out_hdr32[32], uint8_t *out_st);
#endif

/* ---- Сериализованные mailbox AXP202 / RTC (внутри bounded ожидание освобождения mailbox) ---- */
typedef struct {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
} mc_lp_gw_rtc_tm_t;

esp_err_t mc_lp_gw_axp202_request(uint8_t cmd, uint8_t reg, uint8_t value, uint32_t timeout_ms,
                                  uint8_t *out_reg_val, uint16_t *out_bat_mv);
esp_err_t mc_lp_gw_rtc_request(uint8_t cmd, time_t epoch, uint32_t timeout_ms, mc_lp_gw_rtc_tm_t *out_tm);
bool mc_lp_gw_axp202_is_ready(void);
bool mc_lp_gw_rtc_is_ready(void);
uint32_t mc_lp_gw_get_timestamp(void);
void mc_lp_gw_set_tz_offset(int32_t offset_sec);

/* ---- Публикация фильтра/идентичности в shared ---- */
void mc_lp_gw_set_self_identity(const uint8_t pub_key32[32]);
void mc_lp_gw_set_default_hash_size(uint8_t size);
void mc_lp_gw_set_promisc(bool enable);
bool mc_lp_gw_get_promisc(void);
bool mc_lp_gw_add_channel_hash(uint8_t hash);
bool mc_lp_gw_set_channel_hashes(const uint8_t *hashes, uint8_t count);
void mc_lp_gw_set_scope_key(const uint8_t key16[16]);
void mc_lp_gw_set_auto_add_mode(uint8_t mode);

/* ---- Единый аллокатор слотов FRAM ACL (стабильный слот для pubkey, общий для early и sync) ---- */
typedef bool (*mc_lp_gw_acl_keep_fn)(void *ud, const uint8_t pub32[32]);

esp_err_t mc_lp_gw_acl_alloc_slot_for_pub(const uint8_t pub32[32], bool early, uint16_t *out_slot);
/* Удаляет через gateway SYNC-слоты, чей pub не проходит keep_cb, и освобождает их в карте. */
int mc_lp_gw_acl_prune_sync(mc_lp_gw_acl_keep_fn keep_cb, void *ud, uint32_t per_cmd_timeout_ms);

#ifdef __cplusplus
}
#endif
