#include "sdkconfig.h"
#include "meshcore_manager.h"
#include "meshcore/mc_lp_gateway.h"

#if CONFIG_MESHOK_MC_TEST_FAULTS

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "ulp_lp_core.h"

#include "meshcore_storage.h"
#include "meshcore_shared.h"
#include "mc_diag.h"
#include "sleep_manager.h"
#include "mc_ui_selftest.h"

static const char *TAG = "mc_selftest";
static meshcore_shared_t *sh;
extern uint32_t ulp_meshcore_shared;
static unsigned s_pass = 0, s_fail = 0;
static int32_t s_last_frc = 0;
static uint16_t s_last_u16 = 0;

#define ST_FAULT_OPEN   (1u << 0)
#define ST_FAULT_WRITE  (1u << 1)
#define ST_FAULT_FFLUSH (1u << 2)
#define ST_FAULT_CLOSE  (1u << 3)


static void log_lp_stack_paint(const char *tag)
{
#if CONFIG_MESHOK_LP_STACK_PAINT
    extern char ulp___stack_top;
    uint32_t bss_end = sh->lp_bor_count;
    uintptr_t top = (uintptr_t)&ulp___stack_top;
    if (bss_end > 0x50100000u && bss_end < top) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)bss_end;
        uint32_t cap = (uint32_t)(top - bss_end), i = 0;
        while (i < cap && p[i] == 0xA5u) i++;
        ESP_LOGW(TAG, "SELFTEST LP-STACK-PAINT[%s] capacity=%lu max_used=%lu min_free=%lu",
                 tag, (unsigned long)cap, (unsigned long)(cap - i), (unsigned long)i);
    }
#endif
}

void mc_client_run_smoke_tests(unsigned *pass_inout, unsigned *fail_inout);

static void selftest_main_task(void *arg)
{
    (void)arg;
    sh = meshcore_get_shared();
    if (!sh) {
        sh = (meshcore_shared_t *)&ulp_meshcore_shared;
    }
    ESP_LOGW(TAG, "SELFTEST starting in 10 s (MC_TEST_FAULTS build)...");
    uint32_t orig_auto_sleep = sleep_get_auto_timeout();
    sleep_set_auto_timeout(0);
    vTaskDelay(pdMS_TO_TICKS(10000));

    /* Убедимся, что SD смонтирована и storage инициализирован */
    int waits = 0;
    while (!meshcore_storage_is_inited() && waits < 50) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waits++;
    }

    /* В режиме core_v2 legacy drain/defer тесты фаз A/B/C не запускаются: проверяем клиентский контракт CS2. */
    mc_client_run_smoke_tests(&s_pass, &s_fail);

    log_lp_stack_paint("final");
    sleep_set_auto_timeout(orig_auto_sleep);
    ESP_LOGW(TAG, "SELFTEST_SUMMARY pass=%u fail=%u", s_pass, s_fail);
    ESP_LOGW(TAG, "SELFTEST_DONE");
    mc_ui_selftest_notify_s12_done();
    vTaskDelete(NULL);
}

void meshcore_start_selftest_task(void)
{
    xTaskCreate(selftest_main_task, "mc_selftest", 16384, NULL, 3, NULL);
}

#else

void meshcore_start_selftest_task(void) {}

#endif
