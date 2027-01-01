/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_sleep.h"
#include "esp_sntp.h"
#include "meshcore_platform.h"
#include "esp_err.h"
#include "nvs.h"
#include "app_sntp.h"

#define TIMEZONE        "MSK-3"
#define SERVER_NAME_0   "ntp.aliyun.com"
#define SERVER_NAME_1   "time.asia.apple.com"
#define SERVER_NAME_2   "pool.ntp.org"

static const char *TAG = "sntp";

static void obtain_time(void);
static void initialize_sntp(void);

#ifdef CONFIG_SNTP_TIME_SYNC_METHOD_CUSTOM
void sntp_sync_time(struct timeval *tv)
{
    settimeofday(tv, NULL);
    app_time_save_to_nvs(tv);
    ESP_LOGI(TAG, "Time is synchronized from custom code");
    sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED);
}
#endif

static void time_sync_notification_cb(struct timeval *tv)
{
    ESP_LOGI(TAG, "Notification of a time synchronization event, sec=%lu", tv->tv_sec);
    settimeofday(tv, NULL);
    app_time_save_to_nvs(tv);
}

bool app_time_save_to_nvs(const struct timeval *tv)
{
    if (!tv)
        return false;
    ESP_LOGI(TAG, "Attempting to save time to RTC: %ld", (long)tv->tv_sec);
    esp_err_t err = meshcore_rtc_write_time((time_t)tv->tv_sec);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Saved time to DS3231M RTC: %ld", (long)tv->tv_sec);
        return true;
    }
    
    /* Fetch internal driver error from shared memory */
    uint8_t internal_err = meshcore_platform_rtc_last_error();
    
    ESP_LOGW(TAG, "Failed to save time to DS3231M RTC: %s (err=0x%x, internal_err=%d)", 
             esp_err_to_name(err), err, internal_err);
    return false;
}

bool app_time_restore_from_nvs(void)
{
    time_t epoch = 0;
    if (meshcore_rtc_read_time(&epoch) == ESP_OK) {
        struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
        if (settimeofday(&tv, NULL) == 0) {
            struct tm tmv;
            localtime_r(&epoch, &tmv);
            char buf[64];
            strftime(buf, sizeof(buf), "%c", &tmv);
            ESP_LOGI(TAG, "Restored time from DS3231M RTC: %s (epoch=%ld)", buf, (long)epoch);
            return true;
        } else {
            ESP_LOGW(TAG, "Failed to set system time from DS3231M epoch");
            return false;
        }
    }
    ESP_LOGW(TAG, "Failed to read time from DS3231M RTC via LP-core");
    return false;
}

void app_sntp_init(void)
{
    static bool sntp_initialized = false;
    time_t now;
    struct tm timeinfo;

    if (sntp_initialized) {
        return;
    }

    app_time_restore_from_nvs();

    time(&now);
    localtime_r(&now, &timeinfo);

    /* Restore timezone from NVS, default to MSK (UTC+3) if not saved */
    {
        int32_t tz_off = 10800; /* default MSK UTC+3 */
        app_tz_restore_from_nvs(&tz_off);
        int tz_hours = tz_off / 3600;
        char tz_str[16];
        if (tz_hours >= 0) {
            snprintf(tz_str, sizeof(tz_str), "UTC-%d", tz_hours);
        } else {
            snprintf(tz_str, sizeof(tz_str), "UTC+%d", -tz_hours);
        }
        setenv("TZ", tz_str, 1);
        tzset();
        ESP_LOGI(TAG, "TZ restored: %s (offset=%ld)", tz_str, (long)tz_off);
    }

    // Is time set? If not, tm_year will be (1970 - 1900).
    if (timeinfo.tm_year < (2016 - 1900)) {
        ESP_LOGI(TAG, "Time is not set yet. Connecting to WiFi and getting time over NTP.");
        obtain_time();
        // update 'now' variable with current time
        time(&now);
    }
#ifdef CONFIG_SNTP_TIME_SYNC_METHOD_SMOOTH
    else {
        // add 500 ms error to the current system time.
        // Only to demonstrate a work of adjusting method!
        {
            ESP_LOGI(TAG, "Add a error for test adjtime");
            struct timeval tv_now;
            gettimeofday(&tv_now, NULL);
            int64_t cpu_time = (int64_t)tv_now.tv_sec * 1000000L + (int64_t)tv_now.tv_usec;
            int64_t error_time = cpu_time + 500 * 1000L;
            struct timeval tv_error = {.tv_sec = error_time / 1000000L, .tv_usec = error_time % 1000000L};
            settimeofday(&tv_error, NULL);
        }

        ESP_LOGI(TAG, "Time was set, now just adjusting it. Use SMOOTH SYNC method.");
        obtain_time();
        // update 'now' variable with current time
        time(&now);
    }
#endif

    char strftime_buf[64];
    localtime_r(&now, &timeinfo);
    strftime(strftime_buf, sizeof(strftime_buf), "%c", &timeinfo);
    ESP_LOGI(TAG, "The current date/time in Moscow is: %s", strftime_buf);

    if (sntp_get_sync_mode() == SNTP_SYNC_MODE_SMOOTH) {
        struct timeval outdelta;
        while (sntp_get_sync_status() == SNTP_SYNC_STATUS_IN_PROGRESS) {
            adjtime(NULL, &outdelta);
            ESP_LOGI(TAG, "Waiting for adjusting time ... outdelta = %li sec: %li ms: %li us",
                     (long)outdelta.tv_sec,
                     outdelta.tv_usec / 1000,
                     outdelta.tv_usec % 1000);
            vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
    }

    sntp_initialized = true;
}

static void obtain_time(void)
{
    initialize_sntp();

    // wait for time to be set
    time_t now = 0;
    struct tm timeinfo = {0};
    int retry = 0;
    const int retry_count = 10;

    while (sntp_get_sync_status() == SNTP_SYNC_STATUS_RESET && ++retry < retry_count) {
        ESP_LOGI(TAG, "Waiting for system time to be set... (%d/%d)", retry, retry_count);
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }
    time(&now);
    localtime_r(&now, &timeinfo);
}

static void initialize_sntp(void)
{
    ESP_LOGI(TAG, "Initializing SNTP");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, SERVER_NAME_0);
    esp_sntp_setservername(1, SERVER_NAME_1);
    esp_sntp_setservername(2, SERVER_NAME_2);
    esp_sntp_set_time_sync_notification_cb(time_sync_notification_cb);
#ifdef CONFIG_SNTP_TIME_SYNC_METHOD_SMOOTH
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_SMOOTH);
#endif
    esp_sntp_init();
}

/* NVS persistence removed. DS3231M on LP-core is the single source of truth. */

/* ------------------------------------------------------------------ */
/*  Timezone offset persistence in NVS                                 */
/* ------------------------------------------------------------------ */

#define TZ_NVS_NAMESPACE  "storage"
#define TZ_NVS_KEY        "tz_offset"

void app_tz_save_to_nvs(int32_t tz_offset)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TZ_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS for TZ save: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_i32(h, TZ_NVS_KEY, tz_offset);
    if (err == ESP_OK) {
        nvs_commit(h);
        ESP_LOGI(TAG, "Saved TZ offset %ld to NVS", (long)tz_offset);
    } else {
        ESP_LOGW(TAG, "Failed to save TZ offset to NVS: %s", esp_err_to_name(err));
    }
    nvs_close(h);
}

bool app_tz_restore_from_nvs(int32_t *tz_offset)
{
    if (!tz_offset) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TZ_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS for TZ restore: %s", esp_err_to_name(err));
        return false;
    }
    int32_t val = 0;
    err = nvs_get_i32(h, TZ_NVS_KEY, &val);
    nvs_close(h);
    if (err == ESP_OK) {
        *tz_offset = val;
        ESP_LOGI(TAG, "Restored TZ offset %ld from NVS", (long)val);
        return true;
    }
    ESP_LOGW(TAG, "No TZ offset found in NVS, using default");
    return false;
}
