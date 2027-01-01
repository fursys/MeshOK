#pragma once

/**
 * @file axp202_driver.h
 * @brief AXP202 Power Management IC driver for LP-core
 *
 * Manages:
 * - LDO outputs PMIC: LDO2, LDO3, LDO4 (маски регистра 0x12 в axp202_ldo_masks.h;
 *   питание SD-карты здесь не используется — SD на ESP_LDO_VO4)
 * - GPIO reset outputs: GPIO1 (RTC), GPIO2 (GPS), GPIO3 (LoRa)
 * - Power IRQ monitoring via GPIO9 (HP-core controlled)
 * 
 * Communication: I2C on GPIO12 (SDA) / GPIO13 (SCL)
 * I2C Address: 0x34
 */

#include <stdint.h>
#include <stdbool.h>

#include "axp202_ldo_masks.h"

#ifdef __cplusplus
extern "C" {
#endif

/* I2C Configuration */
#define AXP202_I2C_ADDR           0x34

/* Register addresses */
#define AXP202_REG_POWER_STATUS   0x00
#define AXP202_REG_POWER_MODE     0x01

/* AXP202_REG_POWER_STATUS bit definitions */
#define AXP202_STATUS_BAT_CHARGING_DIR  (1 << 2)  /* 1=charging, 0=discharging */
#define AXP202_REG_DCDC3_VOLTAGE  0x27
#define AXP202_REG_LDO23_VOLTAGE  0x28
#define AXP202_REG_LDO_ENABLE     0x12
#define AXP202_REG_GPIO_CTRL1     0x92
#define AXP202_REG_GPIO_CTRL2     0x93
#define AXP202_REG_GPIO_CTRL3     0x94
#define AXP202_REG_GPIO_OUTPUT    0x96
#define AXP202_REG_GPIO_INPUT     0x97

/* IRQ Enable registers */
#define AXP202_REG_IRQ_EN1        0x40
#define AXP202_REG_IRQ_EN2        0x41
#define AXP202_REG_IRQ_EN3        0x42
#define AXP202_REG_IRQ_EN4        0x43
#define AXP202_REG_IRQ_EN5        0x44

/* IRQ Status registers */
#define AXP202_REG_IRQ_STAT1      0x48
#define AXP202_REG_IRQ_STAT2      0x49
#define AXP202_REG_IRQ_STAT3      0x4A
#define AXP202_REG_IRQ_STAT4      0x4B
#define AXP202_REG_IRQ_STAT5      0x4C

#define AXP202_REG_ADC_ENABLE1    0x82
#define AXP202_REG_ADC_SAMP_RATE  0x84

#define AXP202_REG_BAT_VOLT_H     0x78
#define AXP202_REG_BAT_VOLT_L     0x79
#define AXP202_REG_CHARGE_CURR_H  0x7A
#define AXP202_REG_CHARGE_CURR_L  0x7B
#define AXP202_REG_DISCHARGE_CURR_H 0x7C
#define AXP202_REG_DISCHARGE_CURR_L 0x7D
#define AXP202_REG_INT_STATUS1    0x48
#define AXP202_REG_INT_STATUS2    0x49
#define AXP202_REG_INT_STATUS3    0x4A
#define AXP202_REG_INT_STATUS4    0x4B
#define AXP202_REG_INT_STATUS5    0x4C
#define AXP202_REG_IRQ_ENABLE1    0x40
#define AXP202_REG_IRQ_ENABLE2    0x41
#define AXP202_REG_IRQ_ENABLE3    0x42
#define AXP202_REG_IRQ_ENABLE4    0x43
#define AXP202_REG_IRQ_ENABLE5    0x44

/* LDO-каналы самого PMIC AXP202 (axp202_ldo_t) и маски регистра 0x12 — в axp202_ldo_masks.h.
 * Питание SD-карты на этой плате от внутреннего ESP_LDO_VO4 ESP32-P4, а не от AXP202 LDO. */

/* GPIO definitions */
typedef enum {
    AXP202_GPIO1 = 0,  /* RTC_RST */
    AXP202_GPIO2 = 1,  /* GPS_RST */
    AXP202_GPIO3 = 2,  /* LORA_RST */
} axp202_gpio_t;

/* Power supply source */
typedef enum {
    AXP202_PSU_ACIN = 0,
    AXP202_PSU_USB = 1,
    AXP202_PSU_BAT = 2,
} axp202_psu_t;

/* Return codes */
typedef enum {
    AXP202_OK = 0,
    AXP202_ERR_I2C = -1,
    AXP202_ERR_INVALID_PARAM = -2,
    AXP202_ERR_TIMEOUT = -3,
} axp202_status_t;

/**
 * @brief Initialize AXP202 on LP I2C bus
 * 
 * Sets up I2C communication and configures default LDO outputs.
 * All LDOs are enabled by default but controlled individually.
 * 
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_init(void);

/**
 * @brief Read battery voltage in millivolts
 * 
 * Battery ADC provides a 12-bit reading over the battery range.
 * Formula: mV = ((ADC_MSB << 4) | (ADC_LSB & 0x0F)) * 1.1
 * 
 * @param[out] voltage_mv Battery voltage in millivolts
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_read_battery_voltage(uint16_t *voltage_mv);

/**
 * @brief Read charging current in milliamps
 *
 * Charge ADC: 12-bit raw (0x7A MSB + 0x7B bits 3:0), LSB = 0.5 mA.
 * Formula: mA = round(raw * 0.5)
 *
 * @param[out] current_ma Charging current in milliamps
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_read_charge_current(uint16_t *current_ma);

/**
 * @brief Read discharging current in milliamps
 *
 * Discharge ADC: 13-bit raw (0x7C MSB + 0x7D bits 4:0), LSB = 0.5 mA.
 * Formula: mA = round(raw * 0.5)
 *
 * @param[out] current_ma Discharging current in milliamps
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_read_discharge_current(uint16_t *current_ma);

/**
 * @brief Enable LDO output
 * 
 * @param ldo LDO selector (LDO2, LDO3, LDO4)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_ldo_enable(axp202_ldo_t ldo);

/**
 * @brief Disable LDO output
 * 
 * @param ldo LDO selector (LDO2, LDO3, LDO4)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_ldo_disable(axp202_ldo_t ldo);

/**
 * @brief Check if LDO is enabled
 * 
 * @param ldo LDO selector (LDO2, LDO3, LDO4)
 * @param[out] enabled true if LDO is enabled
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_ldo_is_enabled(axp202_ldo_t ldo, bool *enabled);

/**
 * @brief Set GPIO as open-drain output
 * 
 * Configures GPIO to act as open-drain output for device reset control.
 * Initial state can be HIGH (inactive) or LOW (asserted).
 * 
 * GPIO1 -> RTC_RST (active HIGH)
 * GPIO2 -> GPS_RST (active HIGH)
 * GPIO3 -> LORA_RST (active HIGH, not physically connected)
 * 
 * @param gpio GPIO selector (GPIO1, GPIO2, GPIO3)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_gpio_set_output_mode(axp202_gpio_t gpio);

/**
 * @brief Set GPIO output level
 * 
 * @param gpio GPIO selector (GPIO1, GPIO2, GPIO3)
 * @param level 1 for HIGH (inactive/normal), 0 for LOW (asserted/reset)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_gpio_set_level(axp202_gpio_t gpio, int level);

/**
 * @brief Read GPIO input level
 * 
 * @param gpio GPIO selector (GPIO1, GPIO2, GPIO3)
 * @param[out] level GPIO level (1 or 0)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_gpio_read_level(axp202_gpio_t gpio, int *level);

/**
 * @brief Perform device reset via AXP202 GPIO
 * 
 * Generates active-HIGH pulse: LOW → delay → HIGH → delay
 * This resets the specified device.
 * 
 * @param gpio GPIO selector (GPIO1, GPIO2, GPIO3)
 * @param pulse_ms Pulse width in milliseconds (default 10ms)
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_gpio_reset_pulse(axp202_gpio_t gpio, uint16_t pulse_ms);

/**
 * @brief Check active power supply source
 * 
 * Determines which input is currently supplying power.
 * Priority: AC-IN > USB > Battery
 * 
 * @param[out] psu Active power supply source
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_get_power_source(axp202_psu_t *psu);

/**
 * @brief Check if charging is active
 * 
 * @param[out] charging true if charging current > 0
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_is_charging(bool *charging);

/**
 * @brief Read raw I2C register value
 * 
 * For debugging and advanced register access.
 * 
 * @param reg Register address
 * @param[out] value Register value
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_read_register(uint8_t reg, uint8_t *value);

/**
 * @brief Write raw I2C register value
 * 
 * For debugging and advanced register access.
 * 
 * @param reg Register address
 * @param value Register value
 * @return AXP202_OK on success, error code otherwise
 */
int axp202_write_register(uint8_t reg, uint8_t value);

/**
 * @brief Print AXP202 status to console
 * 
 * Useful for debugging power state.
 */
void axp202_print_status(void);

#ifdef __cplusplus
}
#endif

