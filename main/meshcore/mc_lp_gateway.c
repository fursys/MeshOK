#include "mc_lp_gateway.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "ulp_lp_core.h"

#include "mc_diag.h"

static const char *TAG = "mc_gw";

extern uint8_t ulp_meshcore_shared[];

#if CONFIG_MESHOK_MC_TEST_FAULTS
static volatile bool s_gw_test_tx_fail = false;
#endif

#define GW_HIST_SIZE 32u

#define GW_ACL_ORIGIN_NONE  0u
#define GW_ACL_ORIGIN_LP    1u
#define GW_ACL_ORIGIN_EARLY 2u
#define GW_ACL_ORIGIN_SYNC  3u
#define GW_ACL_ORIGIN_DEL   0xFEu

typedef struct {
    bool active;
    uint32_t ticket;
    uint8_t cmd;
    uint64_t start_ms;
    uint32_t timeout_ms;
} gw_cmd_op_t;

typedef struct {
    bool active;
    uint32_t ticket;
    uint64_t start_ms;
    uint32_t timeout_ms;
} gw_tx_op_t;

typedef struct {
    uint32_t ticket;
    mc_lp_result_t res;
} gw_hist_item_t;

typedef struct {
    uint8_t pub[32];
    uint8_t origin;
} gw_acl_meta_t;

static SemaphoreHandle_t s_mu = NULL;
static SemaphoreHandle_t s_axp_mu = NULL;
static SemaphoreHandle_t s_rtc_mu = NULL;
static SemaphoreHandle_t s_tx_sync_mu = NULL;
static StaticSemaphore_t s_mu_buf, s_axp_mu_buf, s_rtc_mu_buf, s_tx_sync_mu_buf;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t s_next_ticket = 1;
static gw_cmd_op_t s_cmd_op;
static gw_tx_op_t s_tx_op;
static gw_hist_item_t s_hist[GW_HIST_SIZE];
static uint32_t s_hist_w = 0;

static uint32_t s_acl_used_bm[MC_ACL_MAX_CONTACTS / 32];
static gw_acl_meta_t *s_acl_meta = NULL;

static inline meshcore_shared_t *sh(void)
{
    return (meshcore_shared_t *)(uintptr_t)ulp_meshcore_shared;
}

static inline uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

void mc_lp_gateway_early_init(void)
{
    taskENTER_CRITICAL(&s_init_mux);
    if (!s_mu) s_mu = xSemaphoreCreateMutexStatic(&s_mu_buf);
    if (!s_axp_mu) s_axp_mu = xSemaphoreCreateMutexStatic(&s_axp_mu_buf);
    if (!s_rtc_mu) s_rtc_mu = xSemaphoreCreateMutexStatic(&s_rtc_mu_buf);
    if (!s_tx_sync_mu) s_tx_sync_mu = xSemaphoreCreateMutexStatic(&s_tx_sync_mu_buf);
    taskEXIT_CRITICAL(&s_init_mux);
}

static uint32_t ms_to_ticks_ceil_u32(uint32_t ms)
{
    return (uint32_t)((ms + (uint32_t)portTICK_PERIOD_MS - 1u) / (uint32_t)portTICK_PERIOD_MS);
}

uint32_t mc_lp_gw_lock(uint32_t timeout_ms)
{
    mc_lp_gateway_early_init();
    if (!s_mu) return 0;
    return xSemaphoreTake(s_mu, (TickType_t)ms_to_ticks_ceil_u32(timeout_ms)) == pdTRUE ? 1u : 0u;
}

void mc_lp_gw_unlock(void)
{
    if (s_mu) xSemaphoreGive(s_mu);
}

static bool gw_try_lock(void)
{
    return mc_lp_gw_lock(0) != 0;
}

meshcore_shared_t *mc_lp_gw_shared(void)
{
    return sh();
}

static uint32_t alloc_ticket_locked(void)
{
    uint32_t t = s_next_ticket++;
    if (s_next_ticket == 0) s_next_ticket = 1;
    if (t == 0) t = s_next_ticket++;
    return t;
}

static void hist_push_locked(uint32_t ticket, const mc_lp_result_t *res)
{
    s_hist[s_hist_w].ticket = ticket;
    s_hist[s_hist_w].res = *res;
    s_hist_w = (s_hist_w + 1u) % GW_HIST_SIZE;
}

static void fill_common_locked(mc_lp_result_t *r)
{
    meshcore_shared_t *s = sh();
    r->tx_result = s->tx_result;
    r->acl_result = s->lp_acl_result;
    r->dump_state = s->dump_state;
    r->sx_err = s->sx1262_error;
    r->lp_initialized = s->lp_initialized;
    r->dump_data_len = s->dump_data_len;
    r->dump_msg_count = s->dump_msg_count;
    r->rx_diag_flags = s->rx_diag_flags;
    r->rx_commit_bytes = s->rx_commit_bytes;
    memcpy(r->tx_resp, (const void *)s->tx_packet, 32);
}

static void gw_eval_cmd_status_locked(const gw_cmd_op_t *op, mc_lp_result_t *r)
{
    r->cmd = op->cmd;
    r->status = MC_LP_TICKET_OK;
    switch (op->cmd) {
    case LP_CMD_RX_COMMIT:
        if (r->dump_state != DUMP_STATE_IDLE ||
            (r->rx_diag_flags & (MC_RX_DIAG_COMMIT_REJECT | MC_RX_DIAG_COMMIT_POS_MISMATCH | MC_RX_DIAG_COMMIT_IO_FAIL))) {
            r->status = MC_LP_TICKET_FAIL;
            MC_DIAG_INC(lp_commit_errors);
        }
        break;
    case LP_CMD_RX_ABORT:
        if (r->dump_state != DUMP_STATE_IDLE) r->status = MC_LP_TICKET_FAIL;
        break;
    case LP_CMD_ACL_WRITE:
        if (r->acl_result == LP_ACL_RESULT_ABORTED) r->status = MC_LP_TICKET_TIMEOUT;
        else if (r->acl_result != LP_ACL_RESULT_OK) r->status = MC_LP_TICKET_FAIL;
        break;
    default:
        break;
    }
}

/* Вызывается только под s_mu. Переводит завершённые или истёкшие по таймауту активные операции
 * в историю результатов и освобождает слоты — вызывающий может не опрашивать брошенный тикет,
 * но активный слот никогда не останется занятым навечно. */
static void gw_housekeeping_locked(void)
{
    uint64_t tnow = now_ms();
    meshcore_shared_t *s = sh();

    if (s_tx_op.active) {
        uint64_t elapsed = (uint64_t)(tnow - s_tx_op.start_ms);
        if (s->command == LP_CMD_NONE && s->tx_result != TX_RESULT_PENDING) {
            mc_lp_result_t r;
            memset(&r, 0, sizeof(r));
            fill_common_locked(&r);
            r.cmd = LP_CMD_TX_PACKET;
            r.elapsed_ms = (uint32_t)elapsed;
            r.status = (s->tx_result == TX_RESULT_SUCCESS) ? MC_LP_TICKET_OK : MC_LP_TICKET_FAIL;
            hist_push_locked(s_tx_op.ticket, &r);
            s_tx_op.active = false;
        } else if (elapsed >= s_tx_op.timeout_ms) {
            mc_lp_result_t r;
            memset(&r, 0, sizeof(r));
            fill_common_locked(&r);
            r.cmd = LP_CMD_TX_PACKET;
            r.elapsed_ms = (uint32_t)elapsed;
            r.status = MC_LP_TICKET_TIMEOUT;
            hist_push_locked(s_tx_op.ticket, &r);
            s_tx_op.active = false;
            MC_DIAG_INC(lp_cmd_timeouts);
        }
    }

    if (s_cmd_op.active) {
        uint64_t elapsed = (uint64_t)(tnow - s_cmd_op.start_ms);
        if (s->command == LP_CMD_NONE) {
            mc_lp_result_t r;
            memset(&r, 0, sizeof(r));
            fill_common_locked(&r);
            gw_eval_cmd_status_locked(&s_cmd_op, &r);
            r.elapsed_ms = (uint32_t)elapsed;
            hist_push_locked(s_cmd_op.ticket, &r);
            s_cmd_op.active = false;
        } else if (elapsed >= s_cmd_op.timeout_ms) {
            mc_lp_result_t r;
            memset(&r, 0, sizeof(r));
            fill_common_locked(&r);
            r.cmd = s_cmd_op.cmd;
            r.elapsed_ms = (uint32_t)elapsed;
            r.status = MC_LP_TICKET_TIMEOUT;
            hist_push_locked(s_cmd_op.ticket, &r);
            s_cmd_op.active = false;
            MC_DIAG_INC(lp_cmd_timeouts);
        }
    }
}

static esp_err_t start_cmd_locked(uint8_t cmd, uint16_t commit_bytes, uint32_t timeout_ms, mc_lp_ticket_t *out_ticket)
{
    gw_housekeeping_locked();
    meshcore_shared_t *s = sh();
    if (!out_ticket) return ESP_ERR_INVALID_ARG;
    if (s->command != LP_CMD_NONE || s_cmd_op.active) return ESP_ERR_INVALID_STATE;
    if (timeout_ms < 20u) timeout_ms = 20u;

    if (cmd == LP_CMD_RX_PEEK || cmd == LP_CMD_RX_COMMIT || cmd == LP_CMD_RX_ABORT) {
        s->rx_diag_flags = 0;
        s->rx_commit_bytes = commit_bytes;
        if (cmd == LP_CMD_RX_PEEK) {
            s->dump_state = DUMP_STATE_IDLE;
        }
    }

    uint32_t ticket = alloc_ticket_locked();
    s_cmd_op.active = true;
    s_cmd_op.ticket = ticket;
    s_cmd_op.cmd = cmd;
    s_cmd_op.start_ms = now_ms();
    s_cmd_op.timeout_ms = timeout_ms;

    s->command = cmd;
    ulp_lp_core_sw_intr_trigger();
    *out_ticket = ticket;
    return ESP_OK;
}

esp_err_t mc_lp_tx_start(const uint8_t *data, uint8_t len, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!data || len == 0 || !out_ticket) return ESP_ERR_INVALID_ARG;
#if CONFIG_MESHOK_MC_TEST_FAULTS
    if (s_gw_test_tx_fail) {
        MC_DIAG_INC(tx_radio_fail);
        return ESP_FAIL;
    }
#endif
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;
    gw_housekeeping_locked();

    meshcore_shared_t *s = sh();
    esp_err_t rc;
    if (s_tx_op.active || s->command != LP_CMD_NONE ||
        s->tx_result == TX_RESULT_PENDING || s->lp_tx_step != 0) {
        rc = ESP_ERR_INVALID_STATE;
        goto out;
    }
    if (timeout_ms < 500u) timeout_ms = 12000u;

    memcpy(s->tx_packet, data, len);
    s->tx_len = len;
    s->tx_result = TX_RESULT_PENDING;

    uint32_t ticket = alloc_ticket_locked();
    s_tx_op.active = true;
    s_tx_op.ticket = ticket;
    s_tx_op.start_ms = now_ms();
    s_tx_op.timeout_ms = timeout_ms;

    s->command = LP_CMD_TX_PACKET;
    ulp_lp_core_sw_intr_trigger();
    *out_ticket = ticket;
    rc = ESP_OK;

out:
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_rx_peek_start(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = start_cmd_locked(LP_CMD_RX_PEEK, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_rx_commit_start(uint16_t commit_bytes, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = start_cmd_locked(LP_CMD_RX_COMMIT, commit_bytes, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_rx_abort_start(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = start_cmd_locked(LP_CMD_RX_ABORT, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_reconfig_start(const mc_lora_config_t *cfg, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!cfg || !out_ticket) return ESP_ERR_INVALID_ARG;
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;

    meshcore_shared_t *s = sh();
    if (s_tx_op.active || s->command != LP_CMD_NONE ||
        s->tx_result == TX_RESULT_PENDING || s->lp_tx_step != 0) {
        mc_lp_gw_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    memcpy((void *)&s->lora_config, cfg, sizeof(mc_lora_config_t));
    esp_err_t rc = start_cmd_locked(LP_CMD_RECONFIG, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_acl_write_async(uint16_t slot, const uint8_t pub_key32[32], const uint8_t enc_secret32[32],
                                mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!pub_key32 || !enc_secret32 || !out_ticket || slot >= MC_ACL_MAX_CONTACTS) return ESP_ERR_INVALID_ARG;
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;

    meshcore_shared_t *s = sh();
    if (s->command != LP_CMD_NONE || s_cmd_op.active) {
        mc_lp_gw_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    s->lp_acl_result = LP_ACL_RESULT_PENDING;
    s->lp_acl_cmd_slot = slot;
    memcpy(s->lp_acl_cmd_data, pub_key32, 32);
    memcpy(s->lp_acl_cmd_data + 32, enc_secret32, 32);
    s->lp_acl_cmd_data[64] = 0x80;

    esp_err_t rc = start_cmd_locked(LP_CMD_ACL_WRITE, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_acl_delete_async(uint16_t slot, mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!out_ticket || slot >= MC_ACL_MAX_CONTACTS) return ESP_ERR_INVALID_ARG;
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;

    meshcore_shared_t *s = sh();
    if (s->command != LP_CMD_NONE || s_cmd_op.active) {
        mc_lp_gw_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s->lp_acl_cmd_slot = slot;
    s->lp_acl_result = LP_ACL_RESULT_PENDING;

    esp_err_t rc = start_cmd_locked(LP_CMD_ACL_DELETE, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

esp_err_t mc_lp_drain_done_async(mc_lp_ticket_t *out_ticket, uint32_t timeout_ms)
{
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;
    esp_err_t rc = start_cmd_locked(LP_CMD_DUMP_DONE, 0, timeout_ms, out_ticket);
    mc_lp_gw_unlock();
    return rc;
}

int mc_lp_poll(mc_lp_ticket_t ticket, mc_lp_result_t *out_res)
{
    if (!ticket || !out_res) return MC_LP_POLL_NOT_FOUND;
    if (!gw_try_lock()) return MC_LP_POLL_PENDING;

    gw_housekeeping_locked();

    for (uint32_t i = 0; i < GW_HIST_SIZE; i++) {
        if (s_hist[i].ticket == ticket) {
            *out_res = s_hist[i].res;
            s_hist[i].ticket = 0;
            mc_lp_gw_unlock();
            return MC_LP_POLL_DONE;
        }
    }

    if ((s_cmd_op.active && s_cmd_op.ticket == ticket) || (s_tx_op.active && s_tx_op.ticket == ticket)) {
        mc_lp_gw_unlock();
        return MC_LP_POLL_PENDING;
    }

    mc_lp_gw_unlock();
    return MC_LP_POLL_NOT_FOUND;
}

esp_err_t mc_lp_rx_window_copy(uint8_t *dst, uint16_t dst_cap, uint16_t *out_len, uint16_t *out_msgs, uint16_t *out_flags, uint8_t out_head32[32])
{
    if (!dst || dst_cap == 0) return ESP_ERR_INVALID_ARG;
    if (!gw_try_lock()) return ESP_ERR_INVALID_STATE;

    meshcore_shared_t *s = sh();
    if (s->dump_state != DUMP_STATE_READY) {
        mc_lp_gw_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t dlen = s->dump_data_len;
    if (dlen > MC_DUMP_BUFFER_SIZE) dlen = MC_DUMP_BUFFER_SIZE;
    if (dlen > dst_cap) dlen = dst_cap;
    if (dlen > 0) memcpy(dst, (const void *)s->dump_buffer, dlen);
    if (out_head32) memcpy(out_head32, (const void *)s->dump_buffer, 32);
    if (out_len) *out_len = dlen;
    if (out_msgs) *out_msgs = s->dump_msg_count;
    if (out_flags) *out_flags = s->rx_diag_flags;
    s->dump_state = DUMP_STATE_CONSUMED;

    mc_lp_gw_unlock();
    return ESP_OK;
}

/* ---- Синхронные bounded обёртки (не вызывать из mc_core_task) ---- */

static esp_err_t wait_ticket_sync(mc_lp_ticket_t ticket, uint32_t timeout_ms, mc_lp_result_t *out)
{
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms + 500ULL;
    for (;;) {
        mc_lp_result_t r;
        memset(&r, 0, sizeof(r));
        int prc = mc_lp_poll(ticket, &r);
        if (prc == MC_LP_POLL_DONE) {
            if (out) *out = r;
            if (r.status == MC_LP_TICKET_OK) return ESP_OK;
            if (r.status == MC_LP_TICKET_TIMEOUT) return ESP_ERR_TIMEOUT;
            return ESP_FAIL;
        }
        if (prc == MC_LP_POLL_NOT_FOUND) return ESP_ERR_NOT_FOUND;
        if (now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(4));
    }
}

esp_err_t mc_lp_gw_tx_sync(const uint8_t *data, uint8_t len, uint32_t timeout_ms)
{
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    mc_lp_gateway_early_init();
    if (xSemaphoreTake(s_tx_sync_mu, (TickType_t)ms_to_ticks_ceil_u32(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint64_t deadline = now_ms() + timeout_ms;
    mc_lp_ticket_t ticket = 0;
    esp_err_t rc = ESP_ERR_TIMEOUT;
    for (;;) {
        rc = mc_lp_tx_start(data, len, &ticket, timeout_ms);
        if (rc == ESP_OK) break;
        if (now_ms() >= deadline) {
            xSemaphoreGive(s_tx_sync_mu);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    mc_lp_result_t res;
    rc = wait_ticket_sync(ticket, timeout_ms, &res);
    if (rc == ESP_OK && res.tx_result != TX_RESULT_SUCCESS) rc = ESP_FAIL;
    xSemaphoreGive(s_tx_sync_mu);
    return rc;
}

esp_err_t mc_lp_gw_reconfig_sync(const mc_lora_config_t *cfg, uint32_t timeout_ms)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    uint64_t deadline = now_ms() + timeout_ms;
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        esp_err_t rc = mc_lp_reconfig_start(cfg, &ticket, timeout_ms);
        if (rc == ESP_OK) break;
        if (now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return wait_ticket_sync(ticket, timeout_ms, NULL);
}

esp_err_t mc_lp_gw_reconfig_checked_sync(const mc_lora_config_t *cfg, uint32_t timeout_ms)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    if (timeout_ms < 500u) timeout_ms = 500u;

    mc_lora_config_t old_cfg;
    memcpy(&old_cfg, (const void *)&sh()->lora_config, sizeof(old_cfg));
    uint8_t err_before = sh()->sx1262_error;

    esp_err_t rc = mc_lp_gw_reconfig_sync(cfg, timeout_ms);
    uint8_t err_after = sh()->sx1262_error;
    bool lp_ready = (sh()->lp_initialized != 0);
    if (rc == ESP_OK && err_after == err_before && lp_ready) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "LoRa reconfig failed (rc=%d sx_err %02X->%02X init=%d), rolling back",
             (int)rc, err_before, err_after, (int)sh()->lp_initialized);
    (void)mc_lp_gw_reconfig_sync(&old_cfg, timeout_ms);
    return (rc == ESP_OK || rc == ESP_FAIL) ? ESP_FAIL : rc;
}

esp_err_t mc_lp_gw_acl_write_sync(uint16_t slot, const uint8_t pub32[32], const uint8_t enc32[32], uint32_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        esp_err_t rc = mc_lp_acl_write_async(slot, pub32, enc32, &ticket, timeout_ms);
        if (rc == ESP_OK) break;
        if (rc != ESP_ERR_INVALID_STATE) return rc;
        if (now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(4));
    }
    return wait_ticket_sync(ticket, timeout_ms, NULL);
}

esp_err_t mc_lp_gw_acl_delete_sync(uint16_t slot, uint32_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        esp_err_t rc = mc_lp_acl_delete_async(slot, &ticket, timeout_ms);
        if (rc == ESP_OK) break;
        if (rc != ESP_ERR_INVALID_STATE) return rc;
        if (now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(4));
    }
    return wait_ticket_sync(ticket, timeout_ms, NULL);
}

esp_err_t mc_lp_gw_drain_done_sync(uint32_t timeout_ms)
{
    uint64_t deadline = now_ms() + timeout_ms;
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        esp_err_t rc = mc_lp_drain_done_async(&ticket, timeout_ms);
        if (rc == ESP_OK) break;
        if (now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return wait_ticket_sync(ticket, timeout_ms, NULL);
}

esp_err_t mc_lp_gw_simple_cmd_sync(uint8_t cmd, uint16_t commit_bytes, uint32_t timeout_ms, uint16_t *out_flags)
{
    mc_lp_gateway_early_init();
    uint64_t t0 = now_ms();
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        if (mc_lp_gw_lock(50)) {
            esp_err_t rc = start_cmd_locked(cmd, commit_bytes, timeout_ms, &ticket);
            mc_lp_gw_unlock();
            if (rc == ESP_OK) break;
        }
        if ((uint64_t)(now_ms() - t0) >= timeout_ms) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(3));
    }

    uint64_t deadline = t0 + (uint64_t)timeout_ms + 1000ULL;
    for (;;) {
        mc_lp_result_t res;
        memset(&res, 0, sizeof(res));
        int prc = mc_lp_poll(ticket, &res);
        if (prc == MC_LP_POLL_DONE) {
            if (out_flags) *out_flags = res.rx_diag_flags;
            return (res.status == MC_LP_TICKET_TIMEOUT) ? ESP_ERR_TIMEOUT : ESP_OK;
        }
        if (prc == MC_LP_POLL_NOT_FOUND || now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(3));
    }
}

esp_err_t mc_lp_gw_rx_peek_copy_sync(uint8_t *dst, uint16_t dst_cap, uint16_t *out_len, uint16_t *out_msgs, uint16_t *out_flags, uint8_t out_head32[32], uint32_t timeout_ms)
{
    esp_err_t rc = mc_lp_gw_simple_cmd_sync(LP_CMD_RX_PEEK, 0, timeout_ms, out_flags);
    if (rc != ESP_OK) return rc;
    uint64_t dl = now_ms() + 200ULL;
    for (;;) {
        esp_err_t crc = mc_lp_rx_window_copy(dst, dst_cap, out_len, out_msgs, out_flags, out_head32);
        if (crc == ESP_OK) return ESP_OK;
        if (now_ms() >= dl) return ESP_ERR_INVALID_STATE;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

#if CONFIG_MESHOK_MC_TEST_FAULTS
void mc_lp_gw_test_inject_stuck_cmd(uint8_t cmd)
{
    mc_lp_gateway_early_init();
    if (mc_lp_gw_lock(500)) {
        /* Имитация залипшей команды LP: command выставлен != LP_CMD_NONE, но SW-прерывание LP НЕ посылается
         * и активные слоты gateway очищены, поэтому housekeeping gateway её сам не снимет. */
        sh()->command = cmd;
        s_cmd_op.active = false;
        s_tx_op.active = false;
        mc_lp_gw_unlock();
    }
}

void mc_lp_gw_test_set_tx_fail(bool fail)
{
    s_gw_test_tx_fail = fail;
}

esp_err_t mc_lp_gw_mc_test_sync(uint8_t sub, uint8_t p1, const uint8_t *data, uint16_t data_len,
                                uint32_t timeout_ms, uint16_t *out_u16, int32_t *out_i32,
                                uint8_t out_hdr32[32], uint8_t *out_st)
{
    mc_lp_gateway_early_init();
    uint64_t t0 = now_ms();
    mc_lp_ticket_t ticket = 0;
    for (;;) {
        if (mc_lp_gw_lock(50)) {
            meshcore_shared_t *s = sh();
            memset(s->tx_packet + 1, 0, 48);
            s->tx_packet[0] = sub;
            if (sub == 0x10) {
                s->tx_packet[1] = (uint8_t)(data_len > 200u ? 200u : data_len);
                if (data && data_len) memcpy(s->tx_packet + 8, data, data_len > 200u ? 200u : data_len);
            } else if (sub == 0x12) {
                s->tx_packet[1] = p1;
            } else if (sub == 0x14) {
                if (data) memcpy(s->tx_packet + 8, data, 32);
            }
            s->rx_commit_bytes = 0;
            esp_err_t rc = start_cmd_locked(LP_CMD_MC_TEST, 0, timeout_ms, &ticket);
            if (rc == ESP_OK) {
                /* start_cmd_locked для не-оконной команды не трогает rx_commit_bytes */
                mc_lp_gw_unlock();
                break;
            }
            mc_lp_gw_unlock();
        }
        if ((uint64_t)(now_ms() - t0) >= timeout_ms) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(3));
    }

    uint64_t deadline = t0 + (uint64_t)timeout_ms + 1000ULL;
    for (;;) {
        mc_lp_result_t res;
        memset(&res, 0, sizeof(res));
        int prc = mc_lp_poll(ticket, &res);
        if (prc == MC_LP_POLL_DONE) {
            if (res.status == MC_LP_TICKET_TIMEOUT) return ESP_ERR_TIMEOUT;
            uint16_t st = res.rx_commit_bytes;
            if (out_u16) *out_u16 = st;
            if (out_st) *out_st = (uint8_t)(st & 0xFFu);
            if (sub == 0x11) {
                if (out_i32) memcpy(out_i32, res.tx_resp, 4);
                return ESP_OK;
            }
            if (sub == 0x13) {
                if (st != 0) return ESP_FAIL;
                if (out_hdr32) memcpy(out_hdr32, res.tx_resp, 32);
                return ESP_OK;
            }
            if (sub == 0x10) return (st == 0 || st == 1) ? ESP_OK : ESP_FAIL;
            return (st == 0) ? ESP_OK : ESP_FAIL;
        }
        if (prc == MC_LP_POLL_NOT_FOUND || now_ms() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}
#endif

#define MC_LP_GW_FENCE_RW() __asm__ volatile("fence rw, rw" ::: "memory")

void mc_lp_gw_hp_phase_set_active(void)
{
    meshcore_shared_t *s = sh();
    if (!s) return;
    s->hp_core_active = 1;
    MC_LP_GW_FENCE_RW();
}

void mc_lp_gw_hp_clear_flags_while_active(void)
{
    meshcore_shared_t *s = sh();
    if (!s) return;
    if (s->hp_core_active) {
        s->sleep_button_pending = 0;
        s->wakeup_reason = WAKEUP_REASON_NONE;
        MC_LP_GW_FENCE_RW();
    }
}

bool mc_lp_gw_hp_consume_button_pending(void)
{
    meshcore_shared_t *s = sh();
    if (!s) return false;
    if (!s->hp_core_active) return false;
    if (s->sleep_button_pending) {
        s->sleep_button_pending = 0;
        MC_LP_GW_FENCE_RW();
        return true;
    }
    return false;
}

esp_err_t mc_lp_gw_wait_command_idle(uint32_t timeout_ms)
{
    mc_lp_gateway_early_init();
    uint64_t start = now_ms();
    for (;;) {
        uint8_t cmd_now = LP_CMD_NONE;
        if (mc_lp_gw_lock(50)) {
            cmd_now = sh()->command;
            mc_lp_gw_unlock();
        } else {
            cmd_now = 0xFFu;
        }
        if (cmd_now == LP_CMD_NONE) {
            MC_LP_GW_FENCE_RW();
            return ESP_OK;
        }
        if ((uint64_t)(now_ms() - start) >= (uint64_t)timeout_ms) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

esp_err_t mc_lp_gw_sleep_handoff_pre_ulp(uint32_t timeout_ms)
{
    esp_err_t rc = mc_lp_gw_wait_command_idle(timeout_ms);
    meshcore_shared_t *s = sh();
    if (s && s->hp_core_active) {
        s->wakeup_reason = WAKEUP_REASON_NONE;
        MC_LP_GW_FENCE_RW();
    }
    return rc;
}

void mc_lp_gw_sleep_handoff_commit(void)
{
    meshcore_shared_t *s = sh();
    if (!s) return;
    s->hp_core_active = 0;
    MC_LP_GW_FENCE_RW();
}

bool mc_lp_gw_sleep_post_handoff_button_read(void)
{
    meshcore_shared_t *s = sh();
    if (!s) return false;
    MC_LP_GW_FENCE_RW();
    uint8_t sbp = s->sleep_button_pending;
    uint8_t wr = s->wakeup_reason;
    MC_LP_GW_FENCE_RW();
    return (sbp != 0) || (wr == WAKEUP_REASON_SLEEP_BUTTON);
}

void mc_lp_gw_watchdog_reset_cmd(void)
{
    mc_lp_gateway_early_init();
    if (mc_lp_gw_lock(200)) {
        sh()->command = LP_CMD_NONE;
        sh()->tx_result = TX_RESULT_FAIL;
        sh()->lp_tx_step = 0;
        sh()->dump_state = DUMP_STATE_IDLE;
        s_cmd_op.active = false;
        s_tx_op.active = false;
        mc_lp_gw_unlock();
    }
}

/* ---- AXP202 / RTC mailbox ---- */

static esp_err_t axp_result_to_esp(uint8_t r)
{
    switch (r) {
    case AXP202_RESULT_OK:        return ESP_OK;
    case AXP202_RESULT_NOT_READY: return ESP_ERR_INVALID_STATE;
    case AXP202_RESULT_INVALID:   return ESP_ERR_INVALID_ARG;
    case AXP202_RESULT_BUSY:      return ESP_ERR_INVALID_STATE;
    default:                      return ESP_FAIL;
    }
}

static esp_err_t rtc_result_to_esp(uint8_t r)
{
    switch (r) {
    case RTC_RESULT_OK:        return ESP_OK;
    case RTC_RESULT_NOT_READY: return ESP_ERR_INVALID_STATE;
    case RTC_RESULT_INVALID:   return ESP_ERR_INVALID_ARG;
    case RTC_RESULT_BUSY:      return ESP_ERR_INVALID_STATE;
    default:                   return ESP_FAIL;
    }
}

esp_err_t mc_lp_gw_axp202_request(uint8_t cmd, uint8_t reg, uint8_t value, uint32_t timeout_ms,
                                  uint8_t *out_reg_val, uint16_t *out_bat_mv)
{
    mc_lp_gateway_early_init();
    if (xSemaphoreTake(s_axp_mu, (TickType_t)ms_to_ticks_ceil_u32(timeout_ms + 1500u)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    meshcore_shared_t *s = sh();
    uint64_t t0 = now_ms();
    while (s->axp202_command != AXP202_CMD_NONE && (uint64_t)(now_ms() - t0) < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (s->axp202_command != AXP202_CMD_NONE) {
        xSemaphoreGive(s_axp_mu);
        return ESP_ERR_TIMEOUT;
    }

    s->axp202_reg = reg;
    s->axp202_value = value;
    s->axp202_result = AXP202_RESULT_PENDING;
    s->axp202_command = cmd;
    ulp_lp_core_sw_intr_trigger();

    t0 = now_ms();
    while (s->axp202_result == AXP202_RESULT_PENDING && (uint64_t)(now_ms() - t0) < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    uint8_t result = s->axp202_result;
    uint8_t val = s->axp202_value;
    uint16_t bat_mv = s->axp202_battery_mv;
    xSemaphoreGive(s_axp_mu);

    if (result == AXP202_RESULT_PENDING) return ESP_ERR_TIMEOUT;
    if (result == AXP202_RESULT_OK) {
        if (out_reg_val) *out_reg_val = val;
        if (out_bat_mv) *out_bat_mv = bat_mv;
        return ESP_OK;
    }
    return axp_result_to_esp(result);
}

esp_err_t mc_lp_gw_rtc_request(uint8_t cmd, time_t epoch, uint32_t timeout_ms, mc_lp_gw_rtc_tm_t *out_tm)
{
    mc_lp_gateway_early_init();
    if (xSemaphoreTake(s_rtc_mu, (TickType_t)ms_to_ticks_ceil_u32(timeout_ms + 1500u)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    meshcore_shared_t *s = sh();
    uint64_t t0 = now_ms();
    while (s->rtc_command != RTC_CMD_NONE && (uint64_t)(now_ms() - t0) < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (s->rtc_command != RTC_CMD_NONE) {
        xSemaphoreGive(s_rtc_mu);
        return ESP_ERR_TIMEOUT;
    }

    if (cmd == RTC_CMD_WRITE_TIME) {
        struct tm local_tm;
        gmtime_r(&epoch, &local_tm);
        s->rtc_year = (uint16_t)(local_tm.tm_year + 1900);
        s->rtc_month = (uint8_t)(local_tm.tm_mon + 1);
        s->rtc_day = (uint8_t)local_tm.tm_mday;
        s->rtc_hour = (uint8_t)local_tm.tm_hour;
        s->rtc_minute = (uint8_t)local_tm.tm_min;
        s->rtc_second = (uint8_t)local_tm.tm_sec;
    }
    s->rtc_error = 0;
    s->rtc_result = RTC_RESULT_PENDING;
    s->rtc_command = cmd;
    ulp_lp_core_sw_intr_trigger();

    t0 = now_ms();
    while (s->rtc_result == RTC_RESULT_PENDING && (uint64_t)(now_ms() - t0) < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    uint8_t result = s->rtc_result;
    mc_lp_gw_rtc_tm_t tmv = {
        .year = s->rtc_year,
        .month = s->rtc_month,
        .day = s->rtc_day,
        .hour = s->rtc_hour,
        .minute = s->rtc_minute,
        .second = s->rtc_second,
    };
    xSemaphoreGive(s_rtc_mu);

    if (result == RTC_RESULT_PENDING) return ESP_ERR_TIMEOUT;
    if (result == RTC_RESULT_OK) {
        if (out_tm) *out_tm = tmv;
        return ESP_OK;
    }
    return rtc_result_to_esp(result);
}

bool mc_lp_gw_axp202_is_ready(void)
{
    return sh()->axp202_ready != 0;
}

bool mc_lp_gw_rtc_is_ready(void)
{
    return sh()->rtc_ready != 0;
}

uint32_t mc_lp_gw_get_timestamp(void)
{
    return (uint32_t)sh()->lp_timestamp;
}

void mc_lp_gw_set_tz_offset(int32_t offset_sec)
{
    /* Поле lp_tz_offset из shared памяти удалено как мёртвое (LP работает в UTC, TZ хранится в TZ env HP). */
    (void)offset_sec;
}

/* ---- Публикация фильтра/идентичности ---- */

void mc_lp_gw_set_self_identity(const uint8_t pub_key32[32])
{
    if (!pub_key32) return;
    if (mc_lp_gw_lock(200)) {
        memcpy(sh()->self_pub_key, pub_key32, 32);
        sh()->self_pub_key_valid = 1;
        sh()->identity_hash = pub_key32[0];
        mc_lp_gw_unlock();
    }
}

void mc_lp_gw_set_default_hash_size(uint8_t size)
{
    if (size < 1) size = 1;
    if (size > 3) size = 3;
    sh()->config_default_hash_size = size;
}

void mc_lp_gw_set_promisc(bool enable)
{
    sh()->promisc_mode = enable ? 1 : 0;
}

bool mc_lp_gw_get_promisc(void)
{
    return sh()->promisc_mode != 0;
}

bool mc_lp_gw_add_channel_hash(uint8_t hash)
{
    if (mc_lp_gw_lock(200)) {
        if (sh()->num_channels >= MC_MAX_CHANNELS) {
            mc_lp_gw_unlock();
            return false;
        }
        sh()->channel_hashes[sh()->num_channels++] = hash;
        mc_lp_gw_unlock();
        return true;
    }
    return false;
}

bool mc_lp_gw_set_channel_hashes(const uint8_t *hashes, uint8_t count)
{
    if (count > MC_MAX_CHANNELS) count = MC_MAX_CHANNELS;
    if (mc_lp_gw_lock(200)) {
        sh()->num_channels = 0;
        memset(sh()->channel_hashes, 0, sizeof(sh()->channel_hashes));
        if (hashes && count > 0) {
            memcpy(sh()->channel_hashes, hashes, count);
            sh()->num_channels = count;
        }
        mc_lp_gw_unlock();
        return true;
    }
    return false;
}

void mc_lp_gw_set_scope_key(const uint8_t key16[16])
{
    if (mc_lp_gw_lock(200)) {
        if (key16) memcpy(sh()->config_scope_key, key16, 16);
        else memset(sh()->config_scope_key, 0, 16);
        mc_lp_gw_unlock();
    }
}

void mc_lp_gw_set_auto_add_mode(uint8_t mode)
{
    sh()->config_auto_add_mode = mode;
}

/* ---- Единый аллокатор слотов FRAM ACL ---- */

static bool bm_get(uint16_t slot)
{
    return (s_acl_used_bm[slot / 32] & (1u << (slot % 32))) != 0;
}

static void bm_set(uint16_t slot, bool used)
{
    if (used) s_acl_used_bm[slot / 32] |= (1u << (slot % 32));
    else s_acl_used_bm[slot / 32] &= ~(1u << (slot % 32));
}

/* Вызывать под s_mu. Обновляет union занятости из lp_acl_index (никогда не сбрасывает чужие биты). */
static esp_err_t acl_map_refresh_locked(void)
{
    if (!s_acl_meta) {
        s_acl_meta = (gw_acl_meta_t *)heap_caps_calloc(MC_ACL_MAX_CONTACTS, sizeof(gw_acl_meta_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_acl_meta) return ESP_ERR_NO_MEM;
    }
    meshcore_shared_t *s = sh();
    for (int p = 0; p < 256; p++) {
        uint16_t slot = s->lp_acl_index[p];
        if (slot < MC_ACL_MAX_CONTACTS) {
            bm_set(slot, true);
            if (s_acl_meta[slot].origin == GW_ACL_ORIGIN_NONE) {
                s_acl_meta[slot].origin = GW_ACL_ORIGIN_LP;
            }
        }
    }
    return ESP_OK;
}

esp_err_t mc_lp_gw_acl_alloc_slot_for_pub(const uint8_t pub32[32], bool early, uint16_t *out_slot)
{
    if (!pub32 || !out_slot) return ESP_ERR_INVALID_ARG;
    if (!mc_lp_gw_lock(1000)) return ESP_ERR_TIMEOUT;

    esp_err_t rc = acl_map_refresh_locked();
    if (rc != ESP_OK) {
        mc_lp_gw_unlock();
        return rc;
    }

    meshcore_shared_t *s = sh();

    /* 1. Полное совпадение pub в карте распределения */
    for (int i = 0; i < MC_ACL_MAX_CONTACTS; i++) {
        if (!bm_get((uint16_t)i)) continue;
        uint8_t orig = s_acl_meta[i].origin;
        if (orig != GW_ACL_ORIGIN_EARLY && orig != GW_ACL_ORIGIN_SYNC && orig != GW_ACL_ORIGIN_LP) continue;
        if (orig == GW_ACL_ORIGIN_LP) continue;
        if (memcmp(s_acl_meta[i].pub, pub32, 32) == 0) {
            if (!early) s_acl_meta[i].origin = GW_ACL_ORIGIN_SYNC;
            *out_slot = (uint16_t)i;
            mc_lp_gw_unlock();
            return ESP_OK;
        }
    }

    /* 2. Существующий слот LP для этого однобайтного префикса */
    uint16_t existing = s->lp_acl_index[pub32[0]];
    if (existing < MC_ACL_MAX_CONTACTS) {
        bm_set(existing, true);
        memcpy(s_acl_meta[existing].pub, pub32, 32);
        if (!early) s_acl_meta[existing].origin = GW_ACL_ORIGIN_SYNC;
        else if (s_acl_meta[existing].origin != GW_ACL_ORIGIN_SYNC) s_acl_meta[existing].origin = GW_ACL_ORIGIN_EARLY;
        *out_slot = existing;
        mc_lp_gw_unlock();
        return ESP_OK;
    }

    /* 3. Первый свободный слот в карте (одинаковая детерминированная политика для early и sync) */
    for (uint16_t i = 0; i < MC_ACL_MAX_CONTACTS; i++) {
        if (!bm_get(i)) {
            bm_set(i, true);
            memcpy(s_acl_meta[i].pub, pub32, 32);
            s_acl_meta[i].origin = early ? GW_ACL_ORIGIN_EARLY : GW_ACL_ORIGIN_SYNC;
            *out_slot = i;
            mc_lp_gw_unlock();
            return ESP_OK;
        }
    }

    mc_lp_gw_unlock();
    return ESP_ERR_NO_MEM;
}

int mc_lp_gw_acl_prune_sync(mc_lp_gw_acl_keep_fn keep_cb, void *ud, uint32_t per_cmd_timeout_ms)
{
    if (!keep_cb) return 0;
    int total_deleted = 0;

    for (;;) {
        uint16_t batch[16];
        int n = 0;
        if (!mc_lp_gw_lock(1000)) break;
        if (acl_map_refresh_locked() != ESP_OK) {
            mc_lp_gw_unlock();
            break;
        }
        for (int i = 0; i < MC_ACL_MAX_CONTACTS && n < 16; i++) {
            if (!bm_get((uint16_t)i)) continue;
            if (s_acl_meta[i].origin != GW_ACL_ORIGIN_SYNC) continue;
            if (keep_cb(ud, s_acl_meta[i].pub)) continue;
            s_acl_meta[i].origin = GW_ACL_ORIGIN_DEL;
            batch[n++] = (uint16_t)i;
        }
        mc_lp_gw_unlock();

        if (n == 0) break;

        for (int i = 0; i < n; i++) {
            esp_err_t rc = mc_lp_gw_acl_delete_sync(batch[i], per_cmd_timeout_ms);
            if (mc_lp_gw_lock(1000)) {
                if (rc == ESP_OK) {
                    bm_set(batch[i], false);
                    s_acl_meta[batch[i]].origin = GW_ACL_ORIGIN_NONE;
                    memset(s_acl_meta[batch[i]].pub, 0, 32);
                    total_deleted++;
                } else {
                    s_acl_meta[batch[i]].origin = GW_ACL_ORIGIN_SYNC;
                }
                mc_lp_gw_unlock();
            }
        }
    }
    return total_deleted;
}
