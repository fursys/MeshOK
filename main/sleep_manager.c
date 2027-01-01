/*
 * sleep_manager.c
 *
 * Этап 6 (R10): обработка запроса сна и доставка их в единый координатор сна
 * mc_sleep_coordinate_deep_sleep(). Сам модуль больше не размонтирует SD, не трогает LP флаги
 * в обход gateway и задачи кооперативно останавливаются без приостановки планировщика.
 *
 * Чтение lv_disp_get_inactive_time() выполняется ТОЛЬКО в контексте LVGL (lv_timer),
 * а задача sleep_monitor_task получает готовое время простоя без обращений к LVGL API.
 * LP-core продолжает приём LoRa и опрос кнопки сна во время сна HP.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_sleep.h"
#include "esp_log.h"
#include "nvs.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"

#include "sleep_manager.h"
#include "meshcore_manager.h"
#include "meshcore/mc_lp_gateway.h"
#include "meshcore/mc_sleep_coordinator.h"
#include "meshcore/mc_core_service.h"

static const char *TAG = "sleep_mgr";

/* NVS key for auto-sleep timeout (seconds, 0 = disabled) */
#define NVS_NS_SLEEP     "storage"
#define NVS_KEY_AUTO_SLP  "auto_slp"

static uint32_t s_auto_sleep_sec = 0;  /* 0 = disabled */
static volatile bool s_screen_awake = false;  /* true only during ACTIVE_USER session with display running */
static volatile bool s_ui_started = false;    /* true once UI/display initialized in this HP session */
static volatile uint32_t s_ui_inactive_ms = 0;
static volatile bool s_idle_timeout_event = false;
static lv_timer_t *s_inactive_timer = NULL;
static uint32_t s_auto_cooldown_until_ms = 0;

/* ------------------------------------------------------------------ */
/*  NVS helpers                                                        */
/* ------------------------------------------------------------------ */

static void load_auto_sleep_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SLEEP, NVS_READONLY, &h) != ESP_OK) return;
    int32_t val = 0;
    if (nvs_get_i32(h, NVS_KEY_AUTO_SLP, &val) == ESP_OK && val >= 0) {
        s_auto_sleep_sec = (uint32_t)val;
    }
    nvs_close(h);
    ESP_LOGI(TAG, "Auto-sleep timeout loaded: %lu s", (unsigned long)s_auto_sleep_sec);
}

static void save_auto_sleep_nvs(uint32_t seconds)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SLEEP, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, NVS_KEY_AUTO_SLP, (int32_t)seconds);
    nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------------------ */
/*  Public API: auto-sleep timeout                                     */
/* ------------------------------------------------------------------ */

void sleep_set_auto_timeout(uint32_t seconds)
{
    s_auto_sleep_sec = seconds;
    save_auto_sleep_nvs(seconds);
    ESP_LOGI(TAG, "Auto-sleep timeout set: %lu s", (unsigned long)seconds);
}

uint32_t sleep_get_auto_timeout(void)
{
    return s_auto_sleep_sec;
}

/* ------------------------------------------------------------------ */
/*  Enter deep sleep                                                   */
/* ------------------------------------------------------------------ */

void enter_deep_sleep(void)
{
    mc_sleep_report_t rep;
    ESP_LOGI(TAG, "User sleep request delegated to mc_sleep_coordinator");
    esp_err_t err = mc_sleep_coordinate_deep_sleep(0, 0, &rep);
    ESP_LOGW(TAG, "enter_deep_sleep returned without sleep (err=%s, result=%d) — staying awake",
             esp_err_to_name(err), (int)rep.result);
}


/* ------------------------------------------------------------------ */
/*  Poll task — checks LP-core sleep button flag & user inactivity     */
/* ------------------------------------------------------------------ */

/* Вызывается строго из контекста LVGL (lv_timer) — единственное место чтения LVGL inactive API. */
static void inactive_lv_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    lv_disp_t *disp = lv_disp_get_default();
    if (!disp) return;
    uint32_t inactive_ms = lv_disp_get_inactive_time(disp);
    s_ui_inactive_ms = inactive_ms;
    if (s_auto_sleep_sec > 0 && s_screen_awake &&
        mc_core_service_get_mode() == MC_CORE_MODE_ACTIVE_USER &&
        inactive_ms >= s_auto_sleep_sec * 1000u) {
        s_idle_timeout_event = true;
    }
}

static void sleep_monitor_task(void *arg)
{
    (void)arg;
    while (1) {
        if (!s_screen_awake) {
            vTaskDelay(pdMS_TO_TICKS(150));
            continue;
        }

        if (mc_lp_gw_hp_consume_button_pending()) {
            ESP_LOGI(TAG, "SLEEP button detected (via LP gateway)");
            enter_deep_sleep();
            continue;
        }

        if (s_auto_sleep_sec > 0 && s_idle_timeout_event) {
            uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
            if ((int32_t)(now_ms - s_auto_cooldown_until_ms) < 0) {
                s_idle_timeout_event = false;
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            uint32_t inactive_ms = s_ui_inactive_ms;
            if (mc_lp_gw_hp_consume_button_pending()) {
                ESP_LOGI(TAG, "SLEEP button before auto-sleep");
                enter_deep_sleep();
                continue;
            }
            if (mc_core_service_get_mode() == MC_CORE_MODE_ACTIVE_USER &&
                inactive_ms >= s_auto_sleep_sec * 1000u) {
                ESP_LOGI(TAG, "User inactive for %lu ms (timeout %lu s) — requesting auto-sleep",
                         (unsigned long)inactive_ms, (unsigned long)s_auto_sleep_sec);
                mc_sleep_report_t rep;
                (void)mc_sleep_coordinate_deep_sleep(MC_SLEEP_FLAG_AUTO, 0, &rep);
                s_auto_cooldown_until_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS) + 5000u;
            }
            s_idle_timeout_event = false;
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

bool sleep_manager_is_screen_awake(void)
{
    return s_screen_awake;
}

void sleep_manager_set_screen_awake(bool awake)
{
    s_screen_awake = awake;
}

bool sleep_manager_ui_started(void)
{
    return s_ui_started;
}

esp_err_t sleep_monitor_init(void)
{
    s_screen_awake = true;  /* called only on UI startup path (backlight on) */
    s_ui_started = true;
    s_idle_timeout_event = false;
    s_ui_inactive_ms = 0;

    /* Load auto-sleep setting from NVS */
    load_auto_sleep_nvs();

    if (!s_inactive_timer) {
        if (bsp_display_lock(0)) {
            s_inactive_timer = lv_timer_create(inactive_lv_timer_cb, 500, NULL);
            bsp_display_unlock();
        }
    }

    BaseType_t ret = xTaskCreate(sleep_monitor_task, "sleep_mon", 3072, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create sleep monitor task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Sleep monitor started (polls LP-core every 100 ms, auto-sleep=%lu s)",
             (unsigned long)s_auto_sleep_sec);
    return ESP_OK;
}
