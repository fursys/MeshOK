/*
 * meshcore_platform.h — чистый платформенный интерфейс HP для приложений (Settings и др.)
 * Без meshcore_shared.h, LVGL и прямого доступа к общей памяти LP.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t battery_mv;
    uint16_t charge_ma;
    uint16_t discharge_ma;
    uint8_t ready;
    uint8_t charging;
    uint8_t power_source;
    uint8_t seq;
    uint8_t result;
    uint8_t error;
} meshcore_axp202_snapshot_t;

/* Снимок кэшированных полей AXP202 из общей памяти (обновляются LP). */
esp_err_t meshcore_platform_axp202_snapshot(meshcore_axp202_snapshot_t *out);
/* Последний код ошибки драйвера DS3231M RTC (0, если нет данных). */
uint8_t meshcore_platform_rtc_last_error(void);

esp_err_t meshcore_axp202_refresh_all(void);
esp_err_t meshcore_axp202_read_register(uint8_t reg, uint8_t *value);
esp_err_t meshcore_axp202_write_register(uint8_t reg, uint8_t value);
esp_err_t meshcore_axp202_get_battery_voltage(uint16_t *voltage);

esp_err_t meshcore_rtc_read_time(time_t *epoch);
esp_err_t meshcore_rtc_write_time(time_t epoch);
bool meshcore_rtc_is_ready(void);
bool meshcore_axp202_is_ready(void);

void meshcore_set_tz_offset(int32_t offset_sec);

#ifdef __cplusplus
}
#endif
