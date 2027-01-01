#include "mc_sd_power.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "../pins_config.h"
#include "mc_diag.h"

#ifdef CONFIG_BSP_SD_MOUNT_POINT
#define MC_SD_MOUNT_POINT CONFIG_BSP_SD_MOUNT_POINT
#else
#define MC_SD_MOUNT_POINT "/sdcard"
#endif

#define MC_SD_LDO_CHAN_ID 4

static const char *TAG = "mc_sd_power";

static sdmmc_card_t *s_card = NULL;
static sd_pwr_ctrl_handle_t s_pwr_ctrl = NULL;
static volatile mc_sd_state_t s_state = MC_SD_STATE_OFF;
static bool s_pwr_ctrl_retained = false; /* handle намеренно оставлен открытым при unmount без power_off_vo4 */

extern bool meshcore_storage_on_store_task(void);

static const int s_sd_pins[] = {
    PIN_SD_D0, PIN_SD_D1, PIN_SD_D2, PIN_SD_D3, PIN_SD_CLK, PIN_SD_CMD
};

/* Возвращает пины SD в состояние входа без подтяжек, без sleep-переопределений и hold.
 * Нужно и перед включением VO4 (карта не подпитывается от GPIO), и перед отключением VO4
 * (иначе подтяжки/линии держат VDD карты через внутренние диоды — по образцу sdmmc_test_sd_end). */
static void sd_pins_release_floating(void)
{
    esp_log_level_t old_level = esp_log_level_get("gpio");
    esp_log_level_set("gpio", ESP_LOG_WARN);
    for (size_t i = 0; i < sizeof(s_sd_pins) / sizeof(s_sd_pins[0]); i++) {
        gpio_num_t pin = (gpio_num_t)s_sd_pins[i];
        gpio_reset_pin(pin);
        gpio_pullup_dis(pin);
        gpio_pulldown_dis(pin);
        gpio_sleep_sel_dis(pin);
        gpio_hold_dis(pin);
    }
    esp_log_level_set("gpio", old_level);
}

esp_err_t mc_sd_power_mount(void)
{
    if (!meshcore_storage_on_store_task()) {
        ESP_LOGE(TAG, "mc_sd_power_mount called off storage_task — rejected");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_card != NULL && s_state == MC_SD_STATE_MOUNTED) {
        return ESP_OK; /* идемпотентно: повторный acquire VO4/handle не создаётся */
    }

    if (s_card != NULL) {
        /* Остаток после неудачного unmount: пробуем корректно размонтировать, VO4 пока не трогаем */
        sd_pwr_ctrl_handle_t pwr_keep = s_pwr_ctrl;
        esp_err_t uerr = esp_vfs_fat_sdcard_unmount(MC_SD_MOUNT_POINT, s_card);
        if (uerr != ESP_OK) {
            ESP_LOGE(TAG, "degraded unmount retry failed: %s — keeping VO4 handle", esp_err_to_name(uerr));
            s_pwr_ctrl = pwr_keep;
            s_state = MC_SD_STATE_UNMOUNT_FAILED_DEGRADED;
            s_pwr_ctrl_retained = true;
            return uerr;
        }
        s_card = NULL;
        sd_pins_release_floating();
    }

    bool have_power_cycle = (s_pwr_ctrl == NULL);

    if (s_pwr_ctrl != NULL && !s_pwr_ctrl_retained) {
        /* Осиротевший handle (не был намеренно оставлен включённым): освобождаем перед новым acquire */
        esp_err_t derr = sd_pwr_ctrl_del_on_chip_ldo(s_pwr_ctrl);
        if (derr != ESP_OK) {
            ESP_LOGE(TAG, "orphan sd_pwr_ctrl_del failed: %s — refusing stacked acquire", esp_err_to_name(derr));
            return derr;
        }
        s_pwr_ctrl = NULL;
        have_power_cycle = true;
    }

    sd_pins_release_floating();

    sd_pwr_ctrl_handle_t pwr = s_pwr_ctrl;
    bool new_handle = false;
    if (pwr == NULL) {
        sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = MC_SD_LDO_CHAN_ID };
        esp_err_t rerr = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &pwr);
        if (rerr != ESP_OK) {
            ESP_LOGE(TAG, "sd_pwr_ctrl_new_on_chip_ldo(chan=4) failed: %s", esp_err_to_name(rerr));
            s_state = MC_SD_STATE_OFF;
            return rerr;
        }
        new_handle = true;
    }

    /* Пауза на установление напряжения карты перед командной инициализацией */
    vTaskDelay(pdMS_TO_TICKS(have_power_cycle ? 20 : 5));

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = pwr;

    sdmmc_slot_config_t slot_cfg = {
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };

    /* Форматирование запрещено жёстко, независимо от CONFIG_BSP_SD_FORMAT_ON_MOUNT_FAIL */
    esp_vfs_fat_sdmmc_mount_config_t mnt_cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 64 * 1024,
    };

    sdmmc_card_t *card = NULL;
    esp_err_t merr = esp_vfs_fat_sdmmc_mount(MC_SD_MOUNT_POINT, &host, &slot_cfg, &mnt_cfg, &card);
    if (merr != ESP_OK) {
        /* VFS при ошибке сам сделал call_host_deinit (если host_inited) и free(card).
         * Повторно host не деинициализируем и card не трогаем. Освобождаем только LDO handle,
         * если он был создан нами в этом вызове; намеренно retained handle сохраняем. */
        ESP_LOGW(TAG, "esp_vfs_fat_sdmmc_mount failed: %s (%d)", esp_err_to_name(merr), (int)merr);
        s_card = NULL;
        if (new_handle) {
            esp_err_t derr = sd_pwr_ctrl_del_on_chip_ldo(pwr);
            if (derr == ESP_OK) {
                pwr = NULL;
            } else {
                ESP_LOGE(TAG, "sd_pwr_ctrl_del after mount fail failed: %s", esp_err_to_name(derr));
            }
        }
        s_pwr_ctrl = pwr;
        s_pwr_ctrl_retained = (pwr != NULL);
        s_state = MC_SD_STATE_OFF;
        return merr;
    }

    s_card = card;
    s_pwr_ctrl = pwr;
    s_pwr_ctrl_retained = false;
    s_state = MC_SD_STATE_MOUNTED;
    ESP_LOGI(TAG, "SD mounted on %s (VO4 handle %s, max_freq=%d kHz, format=false)",
             MC_SD_MOUNT_POINT, new_handle ? "new" : "reused", host.max_freq_khz);
    return ESP_OK;
}

esp_err_t mc_sd_power_unmount_ex(bool power_off_vo4)
{
    if (!meshcore_storage_on_store_task()) {
        ESP_LOGE(TAG, "mc_sd_power_unmount_ex called off storage_task — rejected");
        return ESP_ERR_INVALID_STATE;
    }

    sd_pwr_ctrl_handle_t pwr = s_pwr_ctrl; /* сохраняем до unmount: при OK VFS делает free(card) */

    if (s_card != NULL) {
        esp_err_t uerr = esp_vfs_fat_sdcard_unmount(MC_SD_MOUNT_POINT, s_card);
        if (uerr != ESP_OK) {
            /* card НЕ освобождаем и не трогаем; VO4 не выключаем поверх сомнительного состояния ФС */
            ESP_LOGE(TAG, "esp_vfs_fat_sdcard_unmount failed: %s — keeping VO4 on (degraded)", esp_err_to_name(uerr));
            MC_DIAG_INC(storage_unmount_errors);
            g_mc_diag.sd_last_err = (int32_t)uerr;
            s_pwr_ctrl = pwr;
            s_state = MC_SD_STATE_UNMOUNT_FAILED_DEGRADED;
            s_pwr_ctrl_retained = true;
            return uerr;
        }
        /* Успех: VFS уже выполнил deinit host и free(card) — указатель больше не читаем */
        s_card = NULL;
        MC_DIAG_INC(sd_unmount_count);
    }

    sd_pins_release_floating();

    if (power_off_vo4) {
        if (s_pwr_ctrl != NULL) {
            esp_err_t derr = sd_pwr_ctrl_del_on_chip_ldo(s_pwr_ctrl);
            if (derr == ESP_OK) {
                s_pwr_ctrl = NULL;
                s_pwr_ctrl_retained = false;
                s_state = MC_SD_STATE_OFF;
                return ESP_OK;
            }
            /* При ошибке release sd_pwr_ctrl_del_on_chip_ldo сам не освободил handle — указатель сохраняем */
            ESP_LOGE(TAG, "sd_pwr_ctrl_del_on_chip_ldo failed: %s (handle pointer kept)", esp_err_to_name(derr));
            g_mc_diag.sd_last_err = (int32_t)derr;
            s_pwr_ctrl_retained = false;
            s_state = MC_SD_STATE_OFF;
            return derr;
        }
        s_pwr_ctrl_retained = false;
        s_state = MC_SD_STATE_OFF;
        return ESP_OK;
    }

    /* VO4 остаётся включённым: handle сохраняется и переиспользуется следующим MOUNT_SD */
    s_pwr_ctrl_retained = (s_pwr_ctrl != NULL);
    s_state = MC_SD_STATE_OFF;
    return ESP_OK;
}

bool mc_sd_power_is_mounted(void)
{
    return (s_card != NULL && s_state == MC_SD_STATE_MOUNTED);
}

mc_sd_state_t mc_sd_power_state(void)
{
    return s_state;
}

bool mc_sd_power_handle_held(void)
{
    return (s_pwr_ctrl != NULL);
}
