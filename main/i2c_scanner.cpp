#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_err.h"
#include "../pins_config.h"

static const char *TAG = "I2C_SCANNER";

#define I2C_MASTER_SCL_IO           PIN_TOUCH_I2C_SCL
#define I2C_MASTER_SDA_IO           PIN_TOUCH_I2C_SDA
#define I2C_MASTER_FREQ_HZ          100000 // 100kHz
#define I2C_MASTER_TIMEOUT_MS       1000

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "I2C Scanner starting...");
    ESP_LOGI(TAG, "SCL: GPIO %d, SDA: GPIO %d", I2C_MASTER_SCL_IO, I2C_MASTER_SDA_IO);
    
    // Настройка I2C master bus
    i2c_master_bus_config_t i2c_bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = (gpio_num_t)I2C_MASTER_SDA_IO,
        .scl_io_num = (gpio_num_t)I2C_MASTER_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    
    i2c_master_bus_handle_t bus_handle;
    esp_err_t ret = i2c_new_master_bus(&i2c_bus_config, &bus_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C master bus init failed: %s", esp_err_to_name(ret));
        return;
    }
    
    ESP_LOGI(TAG, "I2C bus initialized successfully");
    ESP_LOGI(TAG, "Scanning I2C bus (0x00 - 0x7F)...");
    ESP_LOGI(TAG, "");
    
    // Сканируем все адреса от 0x00 до 0x7F
    int devices_found = 0;
    
    for (uint8_t addr = 0x00; addr <= 0x7F; addr++) {
        // Создаём временное устройство для проверки
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addr,
            .scl_speed_hz = I2C_MASTER_FREQ_HZ,
        };
        
        i2c_master_dev_handle_t dev_handle;
        ret = i2c_master_bus_add_device(bus_handle, &dev_cfg, &dev_handle);
        if (ret != ESP_OK) {
            continue;
        }
        
        // Попробуем прочитать 1 байт
        uint8_t data;
        ret = i2c_master_receive(dev_handle, &data, 1, I2C_MASTER_TIMEOUT_MS);
        
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Device found at address 0x%02X", addr);
            devices_found++;
            
            // Специальные комментарии для известных устройств
            if (addr == 0x5D || addr == 0x14) {
                ESP_LOGI(TAG, "  -> Possible GT911 touch controller!");
            }
        }
        
        i2c_master_bus_rm_device(dev_handle);
        
        // Небольшая задержка между проверками
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "Scan complete. Found %d device(s)", devices_found);
    
    if (devices_found == 0) {
        ESP_LOGW(TAG, "No I2C devices found!");
        ESP_LOGW(TAG, "Possible issues:");
        ESP_LOGW(TAG, "  1. Check I2C wiring (SDA, SCL, GND, VCC)");
        ESP_LOGW(TAG, "  2. Check pull-up resistors (should be 4.7K-10K ohm)");
        ESP_LOGW(TAG, "  3. Check device power supply");
        ESP_LOGW(TAG, "  4. Verify correct GPIO pins");
    }
    
    // Держим приложение активным
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGI(TAG, "Scanner idle... (rescanning in 5 seconds)");
        
        // Повторное сканирование
        devices_found = 0;
        for (uint8_t addr = 0x00; addr <= 0x7F; addr++) {
            i2c_device_config_t dev_cfg = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address = addr,
                .scl_speed_hz = I2C_MASTER_FREQ_HZ,
            };
            
            i2c_master_dev_handle_t dev_handle;
            ret = i2c_master_bus_add_device(bus_handle, &dev_cfg, &dev_handle);
            if (ret != ESP_OK) continue;
            
            uint8_t data;
            ret = i2c_master_receive(dev_handle, &data, 1, I2C_MASTER_TIMEOUT_MS);
            
            if (ret == ESP_OK) {
                ESP_LOGI(TAG, "Device at 0x%02X", addr);
                devices_found++;
            }
            
            i2c_master_bus_rm_device(dev_handle);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        
        if (devices_found > 0) {
            ESP_LOGI(TAG, "Rescan: %d device(s) found", devices_found);
        }
    }
}
