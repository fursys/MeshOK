#pragma once

/*
 * Этап 6 шаг 2 (R2): единственный владелец mount/unmount SD и питания ESP_LDO_VO4.
 * Питание SD = ESP_LDO_VO4 (канал 4 on-chip LDO самого ESP32-P4), НЕ AXP202.
 * Обращения к AXP202 здесь запрещены. Внешний файл BSP не используется и не меняется.
 *
 * mc_sd_power_mount() и mc_sd_power_unmount_ex() выполняются ТОЛЬКО на storage_task
 * (проверяется через meshcore_storage_on_store_task()). Внешние потоки вызывают
 * meshcore_storage_mount_sd() / meshcore_storage_unmount_sd(), которые ставят
 * команды MOUNT_SD / UNMOUNT_SD в очередь storage_task.
 */

#include <stdbool.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef CONFIG_MESHOK_SD_LDO_VO4_OFF_IN_SLEEP
#define MC_SD_VO4_OFF_IN_SLEEP_FLAG 1
#else
#define MC_SD_VO4_OFF_IN_SLEEP_FLAG 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MC_SD_STATE_OFF = 0,
    MC_SD_STATE_MOUNTED = 1,
    MC_SD_STATE_UNMOUNT_FAILED_DEGRADED = 2
} mc_sd_state_t;

/* Только для вызова на storage_task (проверяется внутри). */
esp_err_t mc_sd_power_mount(void);
/* power_off_vo4=false оставляет handle VO4 открытым для следующего mount (VO4 не отключается);
 * power_off_vo4=true разряжает пины GPIO39-44 без подтяжек и вызывает sd_pwr_ctrl_del_on_chip_ldo. */
esp_err_t mc_sd_power_unmount_ex(bool power_off_vo4);

bool mc_sd_power_is_mounted(void);
mc_sd_state_t mc_sd_power_state(void);
/* Диагностика для тестов/логов: держится ли сейчас открытым handle LDO канала 4. */
bool mc_sd_power_handle_held(void);

#ifdef __cplusplus
}
#endif
