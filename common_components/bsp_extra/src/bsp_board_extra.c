/*
 * SPDX-FileCopyrightText: 2015-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/ledc.h"

#include "bsp/esp-bsp.h"
#include "bsp_board_extra.h"
#include "file_iterator.h"

static const char *TAG = "bsp_extra_board";

/* Audio functions removed to reduce dependencies */

/**************************************************************************************************
 *
 * File Iterator Functions
 *
 **************************************************************************************************/

esp_err_t bsp_extra_file_instance_init(const char *path, file_iterator_instance_t **ret_instance)
{
    ESP_RETURN_ON_FALSE(path, ESP_ERR_INVALID_ARG, TAG, "path is NULL");
    ESP_RETURN_ON_FALSE(ret_instance, ESP_ERR_INVALID_ARG, TAG, "ret_instance is NULL");

    file_iterator_instance_t *instance = file_iterator_new(path);
    ESP_RETURN_ON_FALSE(instance, ESP_ERR_NO_MEM, TAG, "file_iterator_new failed");

    *ret_instance = instance;
    ESP_LOGI(TAG, "File iterator initialized for %s with %d files", path, instance->count);

    return ESP_OK;
}
