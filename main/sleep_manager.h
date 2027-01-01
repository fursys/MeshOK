#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start sleep monitor task.
 *
 * Polls meshcore_manager's sleep_button_pending flag.  When the LP-core
 * signals a SLEEP press (while HP is active), this task turns off the
 * display and enters deep sleep.  The LP-core keeps running LoRa RX.
 *
 * Also monitors user inactivity via LVGL's display inactive timer.
 * If auto-sleep timeout is set (> 0 seconds), the device enters deep
 * sleep after that many seconds of no touch/input activity.
 *
 * NOTE: GPIO13 is now owned by the LP-core at all times.
 *       No HP-side GPIO/ISR setup is needed for the button.
 */
esp_err_t sleep_monitor_init(void);

/**
 * Enter deep sleep immediately.
 * Turns off display, notifies LP-core, enables ULP wakeup, sleeps.
 */
void enter_deep_sleep(void);

/**
 * @brief Set auto-sleep timeout (seconds).
 *
 * @param seconds  0 = disabled (never auto-sleep), >0 = sleep after
 *                 this many seconds of user inactivity.
 *                 Value is persisted in NVS.
 */
void sleep_set_auto_timeout(uint32_t seconds);

/**
 * @brief Get current auto-sleep timeout (seconds).
 * @return 0 if disabled, otherwise the timeout in seconds.
 */
uint32_t sleep_get_auto_timeout(void);

/**
 * @brief True only during an active user session with the display running.
 * False on headless LP-core drain wakeups (display never starts) and once
 * enter_deep_sleep() begins.
 */
bool sleep_manager_is_screen_awake(void);

/* Этап 6: внутреннее управление фазой экрана для координатора сна. */
void sleep_manager_set_screen_awake(bool awake);
bool sleep_manager_ui_started(void);

#ifdef __cplusplus
}
#endif
