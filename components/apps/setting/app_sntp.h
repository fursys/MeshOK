/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#ifndef _APP_SNTP_H_
#define _APP_SNTP_H_

#include <stdbool.h>
#include <sys/time.h>


#ifdef __cplusplus
extern "C" {
#endif

void app_sntp_init(void);
bool app_time_restore_from_nvs(void);
bool app_time_save_to_nvs(const struct timeval *tv);
void app_tz_save_to_nvs(int32_t tz_offset);
bool app_tz_restore_from_nvs(int32_t *tz_offset);

#ifdef __cplusplus
}
#endif

#endif
