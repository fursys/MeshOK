/*
 * Этап 6 шаг 2 — предварительный стендовый тест mc_sd_power (R2).
 * Запускается только при CONFIG_MESHOK_MC_STAGE6_SD_TEST=y, без ухода в deep sleep и без UI.
 *
 * Фаза A (100 циклов): MOUNT_SD → append/fflush/fsync/fclose → проверка размера/данных →
 *   UNMOUNT_SD(power_off_vo4=true, полное отключение VO4 через sd_pwr_ctrl_del_on_chip_ldo) →
 *   проверка SD_OFF/handle released → пауза 30 мс → следующий цикл.
 *   В одном непрерывном HP-сеансе. Если handle/ref_cnt утекает, следующий
 *   sd_pwr_ctrl_new_on_chip_ldo(adjustable=true) сразу упадёт с ошибкой acquire.
 * Фаза B (20 циклов): MOUNT_SD → append/flush → UNMOUNT_SD(power_off_vo4=false) при
 *   VO4_OFF_IN_SLEEP=n — проверяет повторный mount/unmount без отключения VO4 и без утечек.
 *
 * Используется только изолированный scratch-файл /sdcard/mc_s6_io_test.bin, который удаляется в конце.
 */

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "meshcore_storage.h"
#include "meshcore/mc_sd_power.h"

#if CONFIG_MESHOK_MC_STAGE6_SD_TEST

static const char *TAG = "s6_sd_test";
#define S6_SCRATCH_PATH "/sdcard/mc_s6_io_test.bin"

static int s6_append_and_verify(uint32_t cycle, size_t *out_expect_total)
{
    size_t total_expected = *out_expect_total;
    size_t chunk = 512;

    FILE *f = fopen(S6_SCRATCH_PATH, "ab");
    if (!f) return -1;

    unsigned char wbuf[512];
    for (size_t i = 0; i < chunk; i++) {
        wbuf[i] = (unsigned char)((cycle * 31u + i) & 0xFFu);
    }
    size_t nw = fwrite(wbuf, 1, chunk, f);
    int fl = fflush(f);
    int fsy = fsync(fileno(f));
    int cl = fclose(f);
    if (nw != chunk || fl != 0 || fsy != 0 || cl != 0) {
        ESP_LOGE(TAG, "append failed cycle=%u nw=%u fl=%d fsy=%d cl=%d", cycle, (unsigned)nw, fl, fsy, cl);
        return -2;
    }
    total_expected += chunk;

    FILE *vf = fopen(S6_SCRATCH_PATH, "rb");
    if (!vf) return -3;
    long sz = -1;
    if (fseek(vf, 0, SEEK_END) == 0) sz = ftell(vf);
    unsigned char tail[512];
    memset(tail, 0, sizeof(tail));
    bool tail_ok = false;
    if (fseek(vf, (long)(total_expected - chunk), SEEK_SET) == 0 && fread(tail, 1, chunk, vf) == chunk) {
        tail_ok = (memcmp(tail, wbuf, chunk) == 0);
    }
    fclose(vf);

    if ((size_t)sz != total_expected || !tail_ok) {
        ESP_LOGE(TAG, "verify failed cycle=%u size=%ld expected=%u tail_ok=%d",
                 cycle, sz, (unsigned)total_expected, (int)tail_ok);
        return -4;
    }

    *out_expect_total = total_expected;
    return 0;
}

void mc_s6_sd_cycle_test_run(void)
{
    ESP_LOGW(TAG, "S6_SD_TEST begin: VO4_OFF_IN_SLEEP=%d", MC_SD_VO4_OFF_IN_SLEEP_FLAG);

    int fail_a = 0, pass_a = 0;
    int fail_b = 0, pass_b = 0;
    uint32_t mount_max_ms = 0, unmount_max_ms = 0;
    size_t expected_bytes = 0;

    /* Старт фазы A с пустого scratch-файла */
    if (meshcore_storage_mount_sd(20000) == ESP_OK) {
        FILE *f = fopen(S6_SCRATCH_PATH, "wb");
        if (f) fclose(f);
        expected_bytes = 0;
        meshcore_storage_unmount_sd(true, 20000);
    }

    for (uint32_t c = 1; c <= 100; c++) {
        uint64_t t0 = esp_timer_get_time();
        esp_err_t merr = meshcore_storage_mount_sd(20000);
        uint32_t m_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000ULL);
        if (m_ms > mount_max_ms) mount_max_ms = m_ms;

        bool cyc_ok = true;
        if (merr != ESP_OK || !meshcore_storage_sd_is_mounted()) {
            ESP_LOGE(TAG, "cycle %u MOUNT failed err=%d mounted=%d", (unsigned)c, (int)merr, (int)meshcore_storage_sd_is_mounted());
            cyc_ok = false;
        } else {
            /* На первом цикле проверяем идемпотентность повторного MOUNT_SD */
            if (c == 1 && meshcore_storage_mount_sd(5000) != ESP_OK) {
                ESP_LOGE(TAG, "idempotent second MOUNT_SD failed");
                cyc_ok = false;
            }
            if (s6_append_and_verify(c, &expected_bytes) != 0) {
                cyc_ok = false;
            }
        }

        uint64_t t1 = esp_timer_get_time();
        esp_err_t uerr = meshcore_storage_unmount_sd(true, 20000);
        uint32_t u_ms = (uint32_t)((esp_timer_get_time() - t1) / 1000ULL);
        if (u_ms > unmount_max_ms) unmount_max_ms = u_ms;

        if (uerr != ESP_OK || mc_sd_power_state() != MC_SD_STATE_OFF || mc_sd_power_handle_held() ||
            meshcore_storage_sd_is_mounted()) {
            ESP_LOGE(TAG, "cycle %u UNMOUNT(power_off=true) failed err=%d state=%d held=%d mounted=%d",
                     (unsigned)c, (int)uerr, (int)mc_sd_power_state(), (int)mc_sd_power_handle_held(),
                     (int)meshcore_storage_sd_is_mounted());
            cyc_ok = false;
        }

        if (cyc_ok) pass_a++; else fail_a++;
        if (c % 10 == 0 || !cyc_ok) {
            ESP_LOGW(TAG, "S6_SD_PROGRESS phase=A cycle=%u pass=%d fail=%d m_max_ms=%lu u_max_ms=%lu",
                     (unsigned)c, pass_a, fail_a, (unsigned long)mount_max_ms, (unsigned long)unmount_max_ms);
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }

    /* Фаза B: 20 циклов без отключения VO4 (handle переиспользуется) */
    for (uint32_t b = 1; b <= 20; b++) {
        uint32_t c = 100 + b;
        bool cyc_ok = true;
        if (meshcore_storage_mount_sd(20000) != ESP_OK || !mc_sd_power_handle_held()) {
            ESP_LOGE(TAG, "phaseB cycle %u MOUNT failed", (unsigned)b);
            cyc_ok = false;
        } else if (s6_append_and_verify(c, &expected_bytes) != 0) {
            cyc_ok = false;
        }
        if (meshcore_storage_unmount_sd(false, 20000) != ESP_OK ||
            meshcore_storage_sd_is_mounted() || mc_sd_power_state() != MC_SD_STATE_OFF) {
            ESP_LOGE(TAG, "phaseB cycle %u UNMOUNT(false) state failed", (unsigned)b);
            cyc_ok = false;
        }
        if (!mc_sd_power_handle_held()) {
            ESP_LOGE(TAG, "phaseB cycle %u expected VO4 handle retained", (unsigned)b);
            cyc_ok = false;
        }
        if (cyc_ok) pass_b++; else fail_b++;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* Финал: освобождение VO4 и удаление scratch-файла */
    esp_err_t final_un = meshcore_storage_unmount_sd(true, 20000);
    bool final_clean = (final_un == ESP_OK && !mc_sd_power_handle_held() &&
                        mc_sd_power_state() == MC_SD_STATE_OFF);
    if (meshcore_storage_mount_sd(20000) == ESP_OK) {
        remove(S6_SCRATCH_PATH);
    }
    meshcore_storage_unmount_sd(true, 20000);

    ESP_LOGI(TAG, "S6_SD_TEST_JSON {\"phaseA_pass\":%d,\"phaseA_fail\":%d,"
             "\"phaseB_pass\":%d,\"phaseB_fail\":%d,\"mount_max_ms\":%lu,\"unmount_max_ms\":%lu,"
             "\"expected_bytes\":%u,\"final_clean\":%d,\"ok\":%d}",
             pass_a, fail_a, pass_b, fail_b, (unsigned long)mount_max_ms, (unsigned long)unmount_max_ms,
             (unsigned)expected_bytes, (int)final_clean,
             (int)(fail_a == 0 && pass_a == 100 && fail_b == 0 && pass_b == 20 && final_clean));
    ESP_LOGW(TAG, "S6_SD_TEST done — halting without deep sleep");

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

#endif /* CONFIG_MESHOK_MC_STAGE6_SD_TEST */
