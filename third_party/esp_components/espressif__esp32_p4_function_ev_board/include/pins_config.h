#pragma once

/* Single source of truth for board pinout. */

#define PIN_NC                      (-1)

/* Display resolution */
#define LCD_H_RES 480
#define LCD_V_RES 800

/* Core peripherals */
#define PIN_BUZZER                  0
#define PIN_FRAM_CS                 6

/* LP SPI (shared bus for LP-core devices) */
#define PIN_LP_MOSI                 2
#define PIN_LP_MISO                 3
#define PIN_LP_SCK                  4

/* LoRa HT-RA62 */
#define PIN_LORA_CS                 5
#define PIN_BUTTON_SLEEP            PIN_NC
#define PIN_LORA_DIO1               7
#define PIN_LORA_BUSY               8
#define PIN_LORA_RST                PIN_NC

/* Power / GPS / low-power I2C */
#define PIN_POWER_IRQ               9
#define PIN_GPS_RX                  10
#define PIN_GPS_TX                  11
#define PIN_LP_SDA                  12
#define PIN_LP_SCL                  13

/* Display / touch */
#define PIN_TOUCH_INT               20
#define PIN_TOUCH_RST               21
#define PIN_LCD_RST                 22
#define PIN_LCD_BACKLIGHT_PWM       23
#define PIN_TOUCH_I2C_SCL           26
#define PIN_TOUCH_I2C_SDA           27
#define PIN_RTC_RST                 28
#define PIN_RTC_INT                 29

/* SD card (unchanged, external BSP component) */
#define PIN_SD_D0                   39
#define PIN_SD_D1                   40
#define PIN_SD_D2                   41
#define PIN_SD_D3                   42
#define PIN_SD_CLK                  43
#define PIN_SD_CMD                  44

/* Display power switch */
#define PIN_LCD_ENABLE              50
/* New board revision: display power switch is active HIGH on GPIO50 */
#define PIN_LCD_ENABLE_ACTIVE_HIGH  1

/* ESP32-C6 CHIP_PU control (C6_CHIP_PU net, active HIGH: 1 = C6 run, 0 = C6 reset; external 10K pull-down) */
#define PIN_C6_RESET                54

/* Compatibility aliases used across project/components */
#define LCD_RST                     PIN_LCD_RST
#define LCD_LED                     PIN_NC
#define DISPLAY_PWR_GPIO            PIN_LCD_ENABLE
#define DISPLAY_PWR_ACTIVE_HIGH     PIN_LCD_ENABLE_ACTIVE_HIGH

#define TP_I2C_SDA                  PIN_TOUCH_I2C_SDA
#define TP_I2C_SCL                  PIN_TOUCH_I2C_SCL
#define TP_RST                      PIN_TOUCH_RST
#define TP_INT                      PIN_TOUCH_INT
