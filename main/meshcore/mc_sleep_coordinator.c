#include "mc_sleep_coordinator.h"
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "meshcore_shared.h"
#include "mc_lp_gateway.h"
#include "mc_core_service.h"
#include "../meshcore_storage.h"
#include "mc_sd_power.h"
#include "../sleep_manager.h"

#include "bsp/display.h"
#ifdef CONFIG_APP_WIFI_BLE_ENABLE
#include "esp_wifi.h"
#endif

static const char *TAG = "mc_sleep_coord";

static volatile int s_sleep_lock = 0;

#define P4_NVS_NS  "mc_p4"
#define P4_NVS_KEY "state"

typedef struct {
    uint32_t fail_streak;
    uint32_t next_attempt_epoch;
} p4_nvs_state_t;

static uint32_t p4_delay_for_streak(uint32_t streak)
{
    static const uint32_t steps_s[] = { 30u, 60u, 120u, 300u, 600u, MC_P4_BACKOFF_MAX_SEC };
    size_t idx = (streak == 0) ? 0 : (size_t)(streak - 1u);
    if (idx >= sizeof(steps_s) / sizeof(steps_s[0])) idx = sizeof(steps_s) / sizeof(steps_s[0]) - 1u;
    return steps_s[idx];
}

static bool p4_load_state(p4_nvs_state_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h;
    if (nvs_open(P4_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = sizeof(*out);
    esp_err_t e = nvs_get_blob(h, P4_NVS_KEY, out, &len);
    nvs_close(h);
    return (e == ESP_OK && len == sizeof(*out));
}

static void p4_save_state(const p4_nvs_state_t *st)
{
    nvs_handle_t h;
    if (nvs_open(P4_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, P4_NVS_KEY, st, sizeof(*st));
    nvs_commit(h);
    nvs_close(h);
}

uint32_t mc_sleep_p4_backoff_streak(void)
{
    p4_nvs_state_t st;
    return p4_load_state(&st) ? st.fail_streak : 0u;
}

uint32_t mc_sleep_p4_backoff_remaining_s(uint32_t now_ts)
{
    p4_nvs_state_t st;
    if (!p4_load_state(&st) || st.fail_streak == 0u || now_ts == 0u || st.next_attempt_epoch == 0u) return 0u;
    if (st.next_attempt_epoch <= now_ts) return 0u;
    uint32_t rem = st.next_attempt_epoch - now_ts;
    if (rem > MC_P4_BACKOFF_MAX_SEC) rem = MC_P4_BACKOFF_MAX_SEC;
    return rem;
}

uint32_t mc_sleep_p4_note_failure(uint32_t now_ts)
{
    p4_nvs_state_t st;
    p4_load_state(&st);
    uint32_t new_streak = st.fail_streak + 1u;
    if (new_streak > 100u) new_streak = 100u;
    uint32_t delay_s = p4_delay_for_streak(new_streak);
    p4_nvs_state_t ns;
    ns.fail_streak = new_streak;
    ns.next_attempt_epoch = (now_ts > 0u) ? (now_ts + delay_s) : 0u;
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    meshcore_shared_t *shp = mc_lp_gw_shared();
    if (shp) shp->s6_diag[S6D_P4_FAIL_TOTAL] = shp->s6_diag[S6D_P4_FAIL_TOTAL] + 1u;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    /* Пишем в NVS только когда изменилась серия неудач (одна запись на завершившуюся неудачную сессию) */
    if (ns.fail_streak != st.fail_streak || ns.next_attempt_epoch != st.next_attempt_epoch) {
        p4_save_state(&ns);
    }
    return delay_s;
}

void mc_sleep_p4_note_success(void)
{
    p4_nvs_state_t st;
    if (p4_load_state(&st) && (st.fail_streak != 0u || st.next_attempt_epoch != 0u)) {
        p4_nvs_state_t zero = { 0u, 0u };
        p4_save_state(&zero);
        ESP_LOGI(TAG, "P4 backoff reset after successful SD save");
    }
}

static uint64_t mono_ms(void)
{
    return (uint64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static void sleep_go_sleep_now(uint64_t timer_wakeup_us)
{
    /* hp_core_active УЖЕ равен 0 — здесь HP ничего не пишет в shared структуру и не шлёт LP команды. */
    esp_task_wdt_reset(); /* кормление/снятие по правилу TWDT (безопасно, если задача не подписана) */
    ESP_LOGI(TAG, "Deep sleep starts now (timer_us=%llu)", (unsigned long long)timer_wakeup_us);
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_deep_sleep_start();
}

static void coordinator_resume_active(const char *why, bool ui_was_awake, bool ui_exists, bool remount_sd, bool to_user)
{
    /* Переход обратно в фазу HP строго по порядку: сначала hp_core_active=1 + fence, потом очистка флагов. */
    mc_lp_gw_hp_phase_set_active();
    mc_lp_gw_hp_clear_flags_while_active();

    if (remount_sd && !meshcore_storage_sd_is_mounted()) {
        for (int a = 0; a < 3; a++) {
            esp_err_t m = meshcore_storage_mount_sd(CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
            if (m == ESP_OK) break;
            ESP_LOGW(TAG, "abort remount MOUNT_SD attempt %d failed: %s", a + 1, esp_err_to_name(m));
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }

    mc_core_service_end_quiesce(to_user);

    if (ui_was_awake && ui_exists && to_user) {
        bsp_display_backlight_on();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        mc_lp_gw_shared()->s6_diag[S6D_BACKLIGHT_CALLS]++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        sleep_manager_set_screen_awake(true);
    }
    ESP_LOGW(TAG, "Sleep aborted -> %s (%s)", to_user ? "ACTIVE_USER" : "HEADLESS_MAINT", why);
}

esp_err_t mc_sleep_coordinate_deep_sleep(uint32_t req_flags, uint64_t timer_wakeup_us,
                                        mc_sleep_report_t *out_report)
{
    mc_sleep_report_t rep;
    rep.result = MC_SLEEP_RES_NONE;
    rep.ui_was_awake = sleep_manager_is_screen_awake();
    rep.p4_drain_leftover = false;
    rep.drain_items = 0;
    rep.flush_err = ESP_OK;
    rep.unmount_err = ESP_OK;
    rep.tx_quiesce_ms = 0;
    rep.total_prep_ms = 0;

    if (__sync_lock_test_and_set(&s_sleep_lock, 1) != 0) {
        rep.result = MC_SLEEP_RES_PREP_ERROR;
        if (out_report) *out_report = rep;
        return ESP_ERR_INVALID_STATE;
    }

    uint64_t t_start = mono_ms();
    bool is_auto = (req_flags & MC_SLEEP_FLAG_AUTO) != 0u;
    bool ui_exists = sleep_manager_ui_started();
    bool remount_needed = false;
    const char *abort_reason = NULL;
    bool abort_is_button = false;

    bool skip_drain = (req_flags & MC_SLEEP_FLAG_SKIP_DRAIN) != 0u;

    /* 1. QUIESCING: новые фоновые jobs/клиентские команды прекращаются, подсветка гаснет для экономии. */
    sleep_manager_set_screen_awake(false);
    if (ui_exists) {
        bsp_display_backlight_off();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        mc_lp_gw_shared()->s6_diag[S6D_BACKLIGHT_CALLS]++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    }
    if (!skip_drain) {
        mc_core_service_begin_quiesce(is_auto);
    }

    /* Повторное нажатие кнопки во время quiesce отменяет сон (проверяем в каждом цикле ожидания). */
    if (mc_lp_gw_hp_consume_button_pending()) {
        abort_reason = "button during quiesce start";
        abort_is_button = true;
        goto cancel_and_resume;
    }

    /* 2. TX quiesce: auto-sleep не стартует при активной пользовательской TX. */
    if (!skip_drain) {
        vTaskDelay(pdMS_TO_TICKS(60)); /* даём mc_core_task обновить снимок состояния TX */
        uint32_t unsent = 0, radio_busy = 0, status_w = 0;
        mc_core_service_get_quiesce_state(&unsent, &radio_busy, &status_w);

        if (is_auto && (unsent > 0 || radio_busy)) {
            ESP_LOGI(TAG, "auto-sleep deferred: unsent=%lu radio_busy=%lu", (unsigned long)unsent, (unsigned long)radio_busy);
            abort_reason = "auto-sleep with active TX";
            abort_is_button = false;
            goto cancel_and_resume;
        }

        if (!is_auto && (unsent > 0 || radio_busy)) {
            uint32_t budget_ms = CONFIG_MESHOK_SLEEP_TX_QUIESCE_TIMEOUT_MS;
            uint64_t t_tx = mono_ms();
            while ((uint32_t)(mono_ms() - t_tx) < budget_ms) {
                vTaskDelay(pdMS_TO_TICKS(100));
                if (mc_lp_gw_hp_consume_button_pending()) {
                    rep.tx_quiesce_ms = (uint32_t)(mono_ms() - t_tx);
                    abort_reason = "button during TX quiesce";
                    abort_is_button = true;
                    goto cancel_and_resume;
                }
                mc_core_service_get_quiesce_state(&unsent, &radio_busy, &status_w);
                if (unsent == 0 && radio_busy == 0) break;
            }
            rep.tx_quiesce_ms = (uint32_t)(mono_ms() - t_tx);
            mc_core_service_get_quiesce_state(&unsent, &radio_busy, &status_w);
            if (unsent > 0 || radio_busy > 0) {
                ESP_LOGW(TAG, "TX quiesce budget %lu ms expired: unsent=%lu radio_busy=%lu -> mark FAILED before sleep",
                         (unsigned long)rep.tx_quiesce_ms, (unsigned long)unsent, (unsigned long)radio_busy);
            }
        }
        /* Запрет новых стартов TX в эфир после quiesce; несданные QUEUED пометятся FAILED при истечении бюджета. */
        mc_core_service_abort_unsent_for_sleep();
    }

    /* 3–4. Общий command LP mailbox в NONE через gateway и полный P3-дренаж FRAM+RAM без лимита времени/окон. */
    {
        meshcore_shared_t *sh = mc_lp_gw_shared();
        if (sh && sh->command != LP_CMD_NONE) {
            /* pre_ulp ниже тоже ждёт command==NONE, но до дренажа активный RX_PEEK/TX не должен пересекаться с P3 */
            (void)mc_lp_gw_wait_command_idle(CONFIG_MESHOK_LP_CMD_TIMEOUT_MS);
        }
    }

    if (skip_drain) {
        /* P4 раннее пробуждение в окне backoff: LP продолжает держать накопленный хвост, SD не трогаем. */
    } else if (mc_core_service_is_running()) {
        int p4_rounds = 0;
        for (;;) {
            int n = mc_core_service_drain_full_sync(1000);
            if (n >= 0) {
                rep.drain_items = n;
                break; /* FRAM+RAM пусты и тихое окно P3 выдержано */
            }
            if (n == -2) {
                /* Порция окна/пакетов ещё обрабатывается — общего лимита сессии НЕТ; проверяем только кнопку. */
                if (mc_lp_gw_hp_consume_button_pending()) {
                    abort_reason = "button during P3 drain";
                    abort_is_button = true;
                    goto cancel_and_resume;
                }
                continue;
            }
            /* P4 RETRY_STORAGE: внутри уже выполнено ограниченное число retries. Даём вторую ограниченную попытку. */
            p4_rounds++;
            ESP_LOGW(TAG, "P3 drain P4 storage error (round=%d, committed_so_far=%d)", p4_rounds, n);
            if (p4_rounds >= 2) {
                rep.p4_drain_leftover = true;
                break; /* уходим дальше с остатком в LP ring по P4, курсоры LP остаются на первом незаписанном */
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (rep.p4_drain_leftover) {
            /* s_rx.total_committed уже учтён внутри core; логируем факт ухода с остатком */
            ESP_LOGW(TAG, "P4 leftover allowed in LP buffers before sleep (RAM/FRAM cursors not advanced for tail)");
        }
    } else {
        extern int meshcore_drain_buffer(void);
        rep.drain_items = meshcore_drain_buffer();
    }

    /* LP_CMD_DUMP_DONE строго после чтения обоих буферов и до смены фазы hp_core_active. */
    if (mc_lp_gw_drain_done_sync(CONFIG_MESHOK_LP_CMD_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "DUMP_DONE via gateway timeout/fail — continuing bounded sleep prep");
    }

    /* 5. Ждём завершения записей статуса TX текущей сессии и FLUSH_BARRIER с bounded timeout. */
    if (!skip_drain) {
        uint64_t fl_deadline = mono_ms() + (uint64_t)CONFIG_MESHOK_SLEEP_FLUSH_BARRIER_TIMEOUT_MS;
        for (;;) {
            uint32_t unsent = 0, radio_busy = 0, status_w = 0;
            mc_core_service_get_quiesce_state(&unsent, &radio_busy, &status_w);
            if (status_w == 0 || mono_ms() >= fl_deadline) break;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    if (!skip_drain && meshcore_storage_sd_is_mounted()) {
        meshcore_storage_wait_retention_idle(2000);
        rep.flush_err = meshcore_storage_flush_barrier(CONFIG_MESHOK_SLEEP_FLUSH_BARRIER_TIMEOUT_MS);
    }
    if (rep.flush_err != ESP_OK) {
        ESP_LOGW(TAG, "FLUSH_BARRIER failed: %s (0x%x) — P4 bounded unmount/sleep without hang",
                 esp_err_to_name(rep.flush_err), (unsigned)rep.flush_err);
    }

    /* UNMOUNT_SD строго на storage_task; bounded повторы P4. При ошибке unmount VO4 остаётся включённым. */
    if (meshcore_storage_sd_is_mounted() || mc_sd_power_state() != MC_SD_STATE_OFF) {
        for (int u = 0; u < 3; u++) {
            rep.unmount_err = meshcore_storage_unmount_sd(MC_SD_VO4_OFF_IN_SLEEP_FLAG != 0,
                                                          CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS);
            if (rep.unmount_err == ESP_OK) break;
            ESP_LOGW(TAG, "UNMOUNT_SD attempt %d failed: %s", u + 1, esp_err_to_name(rep.unmount_err));
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        remount_needed = (rep.unmount_err != ESP_OK) || !meshcore_storage_sd_is_mounted();
    }

    /* 6. Проверка кнопки перед переключением фазы (пока hp_core_active == 1). */
    if (mc_lp_gw_hp_consume_button_pending()) {
        abort_reason = "button before phase switch";
        abort_is_button = true;
        goto cancel_and_resume;
    }

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    if (req_flags & MC_SLEEP_FLAG_HEADLESS) {
        meshcore_shared_t *shd = mc_lp_gw_shared();
        uint32_t flg = 0;
        if (!rep.p4_drain_leftover && rep.flush_err == ESP_OK) flg |= 1u;
        if (shd->fram_msg_count == 0 && !shd->fram_pending_drain) flg |= 2u;
        if (shd->buf_tail == shd->buf_head) flg |= 4u;
        if (rep.p4_drain_leftover) flg |= 16u;
        shd->s6_diag[S6D_LAST_HEADLESS_FLAGS] = flg;
    }
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

    if (mc_lp_gw_sleep_handoff_pre_ulp(CONFIG_MESHOK_LP_CMD_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "handoff pre_ulp command idle timeout — clearing wakeup_reason and continuing");
    }

    /* Источник ULP wakeup разрешается ДО сброса hp_core_active. */
    if (esp_sleep_enable_ulp_wakeup() != ESP_OK) {
        ESP_LOGE(TAG, "esp_sleep_enable_ulp_wakeup failed!");
    }
    if (timer_wakeup_us > 0) {
        esp_err_t trc = esp_sleep_enable_timer_wakeup(timer_wakeup_us);
        if (trc != ESP_OK) ESP_LOGW(TAG, "timer wakeup enable failed: %s", esp_err_to_name(trc));
    } else {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    }

    /* Запись hp_core_active = 0 + RISC-V fence rw,rw. После этого HP НЕ пишет флаги LP и НЕ шлёт команды. */
    mc_lp_gw_sleep_handoff_commit();

    /* Финальная контрольная проверка только на чтение. */
    if (mc_lp_gw_sleep_post_handoff_button_read()) {
        /* Отмена по кнопке: внутри сначала hp_core_active=1 + fence, потом сброс флагов */
        goto cancel_and_resume;
    }

    /* Кнопки нет — wakeup_reason (NONE или свежая сервисная причина) не трогаем. */
    if (ui_exists) {
        bsp_display_power_off();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        mc_lp_gw_shared()->s6_diag[S6D_DISPLAY_PWR_CALLS]++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    }
#ifdef CONFIG_APP_WIFI_BLE_ENABLE
    esp_wifi_stop();
#endif
    rep.total_prep_ms = (uint32_t)(mono_ms() - t_start);
    rep.result = MC_SLEEP_RES_NONE;
    ESP_LOGI(TAG, "Sleep barriers OK (prep_ms=%lu tx_q_ms=%lu drain_items=%d p4_leftover=%d flush=%d unmount=%d vo4_off=%d)",
             (unsigned long)rep.total_prep_ms, (unsigned long)rep.tx_quiesce_ms, rep.drain_items,
             (int)rep.p4_drain_leftover, (int)rep.flush_err, (int)rep.unmount_err, MC_SD_VO4_OFF_IN_SLEEP_FLAG);
    if (out_report) *out_report = rep;
    __sync_lock_release(&s_sleep_lock);

    sleep_go_sleep_now(timer_wakeup_us);
    return ESP_OK; /* unreachable */

cancel_and_resume:
    bool to_user = ((req_flags & MC_SLEEP_FLAG_HEADLESS) == 0u) || abort_is_button;
    coordinator_resume_active(abort_reason ? abort_reason : "cancel requested", rep.ui_was_awake, ui_exists, remount_needed, to_user);
    rep.result = abort_is_button ? MC_SLEEP_RES_ABORT_BUTTON : MC_SLEEP_RES_ABORT_AUTO_TX_BUSY;
    rep.total_prep_ms = (uint32_t)(mono_ms() - t_start);
    if (out_report) *out_report = rep;
    __sync_lock_release(&s_sleep_lock);
    return ESP_OK;
}
