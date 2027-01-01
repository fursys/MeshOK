/**
 * @file axp202_driver.c
 * @brief AXP202 Power Management IC driver implementation for LP-core
 * 
 * This driver communicates with AXP202 via I2C on GPIO12 (SDA) / GPIO13 (SCL)
 * I2C Address: 0x34
 * 
 * The driver handles:
 * - LDO power control (LDO2: LoRa, LDO3: GPS, LDO4: SD Card)
 * - GPIO reset outputs (GPIO1: RTC, GPIO2: GPS, GPIO3: LoRa)
 * - Battery voltage and charging current monitoring
 * - Power supply source detection
 */

#include "axp202_driver.h"
#include "pins_config.h"
#include "ulp_lp_core_i2c.h"

/* LP-core I2C wrappers used by this driver */
static int ulp_lp_core_i2c_read(uint8_t addr, uint8_t reg, uint8_t *value)
{
    esp_err_t ret = lp_core_i2c_master_write_read_device(LP_I2C_NUM_0, addr, &reg, 1, value, 1, -1);
    return (ret == ESP_OK) ? AXP202_OK : AXP202_ERR_I2C;
}

static int ulp_lp_core_i2c_write(uint8_t addr, uint8_t reg, uint8_t value)
{
    uint8_t data[2] = { reg, value };
    esp_err_t ret = lp_core_i2c_master_write_to_device(LP_I2C_NUM_0, addr, data, sizeof(data), -1);
    return (ret == ESP_OK) ? AXP202_OK : AXP202_ERR_I2C;
}

/* Debug logging is disabled in LP build to keep the image small. */
#define AXP202_LOG(message_fmt, ...)
#define AXP202_ERROR(message_fmt, ...)

/* Module state */
static struct {
    bool initialized;
    uint8_t ldo_status;  /* Software mirror в масках регистра 0x12 (AXP202_LDO*_MASK) */
    uint8_t gpio_status; /* Bit flags for GPIO1, GPIO2, GPIO3 */
} axp202_state = {
    .initialized = false,
    .ldo_status = 0x00,
    .gpio_status = 0x00,
};

/**
 * @brief Delay function for LP-core
 * 
 * LP-core uses its own timing. This is a simplified delay.
 * For production, use proper ULP timer APIs.
 */
static void axp202_delay_ms(uint16_t ms)
{
    /* 
     * LP-core runs at ~20 MHz typically
     * Rough: 1ms ≈ 20000 cycles
     * This is a placeholder; real implementation should use ULP timer
     */
    volatile uint32_t count = ms * 20000 / 16;
    while (count--) {
        asm volatile("nop");
    }
}

/**
 * @brief Initialize AXP202 on LP I2C bus
 */
int axp202_init(void)
{
    if (axp202_state.initialized) {
        AXP202_LOG("Already initialized");
        return AXP202_OK;
    }

    /* Read chip ID to verify I2C communication */
    uint8_t chip_id;
    int ret = axp202_read_register(0x03, &chip_id);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to read chip ID, I2C communication error");
        return ret;
    }

    AXP202_LOG("AXP202 detected, chip_id=0x%02x", chip_id);

    /* Configure DC-DC outputs:
     * DCDC1: depends on board (usually ESP32-P4 core/memory, always on)
     * DCDC2: unused, turn OFF (bit 1 = 0)
     * DCDC3: ESP32-P4 main power, turn ON (bit 2 = 1)
     * DCDC ENABLE register is 0x10. We won't strictly touch DCDC1 to avoid crash,
     * but we ensure DCDC2 is OFF and DCDC3 is ON.
     */
    // To be safe, we only configure LDOs as requested. We leave DCDC alone for now
    // as per user request to "not touch DC-DC2, decide later".

    /* Configure LDO outputs (AXP202_REG_LDO_ENABLE = 0x12): исторический закомментированный
     * вариант. Актуальные маски по даташиту: LDO2=BIT2, LDO4=BIT3, LDO3=BIT6, DCDC3=BIT1.
     * Питание SD от ESP_LDO_VO4, а не от этого регистра. */
    /*ret = axp202_write_register(AXP202_REG_LDO_ENABLE, 0x05);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to enable LDOs");
        return ret;
    }
    axp202_state.ldo_status = 0x05;
*/
    /* Configure GPIO pins as open-drain outputs */
    /* GPIO1, GPIO2, GPIO3 set to open-drain output mode */
    ret = axp202_write_register(AXP202_REG_GPIO_CTRL1, 0x00);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to configure GPIO1");
        return ret;
    }

    ret = axp202_write_register(AXP202_REG_GPIO_CTRL2, 0x00);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to configure GPIO2");
        return ret;
    }

    ret = axp202_write_register(AXP202_REG_GPIO_CTRL3, 0x00);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to configure GPIO3");
        return ret;
    }

    /* Set all GPIO outputs to HIGH (inactive/normal state) */
    ret = axp202_write_register(AXP202_REG_GPIO_OUTPUT, 0x07);
    if (ret != AXP202_OK) {
        AXP202_ERROR("Failed to set GPIO outputs");
        return ret;
    }
    axp202_state.gpio_status = 0x07;

    axp202_state.initialized = true;
    AXP202_LOG("Initialization complete: LDOs enabled, GPIOs configured as outputs");

    return AXP202_OK;
}

/**
 * @brief Read battery voltage in millivolts
 */
int axp202_read_battery_voltage(uint16_t *voltage_mv)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t msb, lsb;
    int ret;

    ret = axp202_read_register(AXP202_REG_BAT_VOLT_H, &msb);
    if (ret != AXP202_OK) return ret;

    ret = axp202_read_register(AXP202_REG_BAT_VOLT_L, &lsb);
    if (ret != AXP202_OK) return ret;

    /* AXP202 battery voltage is reported as a 12-bit value.
     * Bit layout: high byte in 0x78, low nibble in 0x79.
     * Conversion: mV = raw * 1.1
     */
    uint16_t raw = ((uint16_t)msb << 4) | (lsb & 0x0F);
    *voltage_mv = (raw * 269) / 250;

    AXP202_LOG("Battery voltage: %u mV", *voltage_mv);
    return AXP202_OK;
}

/**
 * @brief Read charging current in milliamps
 */
int axp202_read_charge_current(uint16_t *current_ma)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t msb, lsb;
    int ret;

    ret = axp202_read_register(AXP202_REG_CHARGE_CURR_H, &msb);
    if (ret != AXP202_OK) return ret;

    ret = axp202_read_register(AXP202_REG_CHARGE_CURR_L, &lsb);
    if (ret != AXP202_OK) return ret;

    /* Battery charge current: 12-bit ADC (LSB bits 3:0), шаг 0.5 мА (AXP202 datasheet + Linux axp20x) */
    uint16_t raw = ((uint16_t)msb << 4) | ((uint16_t)lsb & 0x0Fu);
    *current_ma = (uint16_t)((raw + 1u) / 2u);

    AXP202_LOG("Charge current: %u mA", *current_ma);
    return AXP202_OK;
}

/**
 * @brief Read discharging current in milliamps
 */
int axp202_read_discharge_current(uint16_t *current_ma)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t msb, lsb;
    int ret;

    ret = axp202_read_register(AXP202_REG_DISCHARGE_CURR_H, &msb);
    if (ret != AXP202_OK) return ret;

    ret = axp202_read_register(AXP202_REG_DISCHARGE_CURR_L, &lsb);
    if (ret != AXP202_OK) return ret;

    /* Battery discharge current: 13-bit ADC (LSB bits 4:0), шаг 0.5 мА (проверено по Linux axp20x_adc) */
    uint16_t raw = ((uint16_t)msb << 5) | ((uint16_t)lsb & 0x1Fu);
    *current_ma = (uint16_t)((raw + 1u) / 2u);

    AXP202_LOG("Discharge current: %u mA", *current_ma);
    return AXP202_OK;
}

/**
 * @brief Enable LDO output (PMIC channel LDO2/LDO3/LDO4)
 */
int axp202_ldo_enable(axp202_ldo_t ldo)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t old_reg;
    int ret = axp202_read_register(AXP202_REG_LDO_ENABLE, &old_reg);
    if (ret != AXP202_OK) return ret;

    uint8_t new_reg;
    int rc = axp202_reg12_apply_ldo(old_reg, ldo, true, &new_reg);
    if (rc != 0) return AXP202_ERR_INVALID_PARAM;

    ret = axp202_write_register(AXP202_REG_LDO_ENABLE, new_reg);
    if (ret != AXP202_OK) return ret;

    axp202_state.ldo_status |= axp202_ldo_channel_mask(ldo);
    return AXP202_OK;
}

/**
 * @brief Disable LDO output (PMIC channel LDO2/LDO3/LDO4)
 */
int axp202_ldo_disable(axp202_ldo_t ldo)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t old_reg;
    int ret = axp202_read_register(AXP202_REG_LDO_ENABLE, &old_reg);
    if (ret != AXP202_OK) return ret;

    uint8_t new_reg;
    int rc = axp202_reg12_apply_ldo(old_reg, ldo, false, &new_reg);
    if (rc != 0) return AXP202_ERR_INVALID_PARAM;

    ret = axp202_write_register(AXP202_REG_LDO_ENABLE, new_reg);
    if (ret != AXP202_OK) return ret;

    axp202_state.ldo_status &= (uint8_t)~axp202_ldo_channel_mask(ldo);
    return AXP202_OK;
}

/**
 * @brief Check if LDO is enabled (reads register 0x12)
 */
int axp202_ldo_is_enabled(axp202_ldo_t ldo, bool *enabled)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }
    if (!enabled || axp202_ldo_channel_mask(ldo) == 0) {
        return AXP202_ERR_INVALID_PARAM;
    }

    uint8_t enable_reg;
    int ret = axp202_read_register(AXP202_REG_LDO_ENABLE, &enable_reg);
    if (ret != AXP202_OK) return ret;

    *enabled = (enable_reg & axp202_ldo_channel_mask(ldo)) != 0;
    return AXP202_OK;
}

/**
 * @brief Set GPIO as open-drain output
 */
int axp202_gpio_set_output_mode(axp202_gpio_t gpio)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    if (gpio > AXP202_GPIO3) {
        return AXP202_ERR_INVALID_PARAM;
    }

    /* Register to write depends on GPIO number */
    uint8_t reg = AXP202_REG_GPIO_CTRL1 + gpio;
    int ret = axp202_write_register(reg, 0x00);  /* 0x00 = open-drain output */
    if (ret != AXP202_OK) return ret;

    AXP202_LOG("GPIO%d configured as open-drain output", gpio + 1);
    return AXP202_OK;
}

/**
 * @brief Set GPIO output level
 */
int axp202_gpio_set_level(axp202_gpio_t gpio, int level)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    if (gpio > AXP202_GPIO3) {
        return AXP202_ERR_INVALID_PARAM;
    }

    uint8_t output_reg;
    int ret = axp202_read_register(AXP202_REG_GPIO_OUTPUT, &output_reg);
    if (ret != AXP202_OK) return ret;

    if (level) {
        output_reg |= (1 << gpio);
    } else {
        output_reg &= ~(1 << gpio);
    }

    ret = axp202_write_register(AXP202_REG_GPIO_OUTPUT, output_reg);
    if (ret != AXP202_OK) return ret;

    if (level) {
        axp202_state.gpio_status |= (1 << gpio);
    } else {
        axp202_state.gpio_status &= ~(1 << gpio);
    }

    AXP202_LOG("GPIO%d set to %d", gpio + 1, level);
    return AXP202_OK;
}

/**
 * @brief Read GPIO input level
 */
int axp202_gpio_read_level(axp202_gpio_t gpio, int *level)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    if (gpio > AXP202_GPIO3) {
        return AXP202_ERR_INVALID_PARAM;
    }

    uint8_t input_reg;
    int ret = axp202_read_register(AXP202_REG_GPIO_INPUT, &input_reg);
    if (ret != AXP202_OK) return ret;

    *level = (input_reg >> gpio) & 0x01;
    return AXP202_OK;
}

/**
 * @brief Perform device reset via AXP202 GPIO
 */
int axp202_gpio_reset_pulse(axp202_gpio_t gpio, uint16_t pulse_ms)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    if (gpio > AXP202_GPIO3) {
        return AXP202_ERR_INVALID_PARAM;
    }

    if (pulse_ms == 0) {
        pulse_ms = 10;  /* Default 10ms pulse */
    }

    AXP202_LOG("GPIO%d reset pulse: LOW(%ums)→HIGH", gpio + 1, pulse_ms);

    /* Pull LOW (assert reset) */
    int ret = axp202_gpio_set_level(gpio, 0);
    if (ret != AXP202_OK) return ret;

    axp202_delay_ms(pulse_ms);

    /* Pull HIGH (release reset) */
    ret = axp202_gpio_set_level(gpio, 1);
    if (ret != AXP202_OK) return ret;

    axp202_delay_ms(pulse_ms);

    AXP202_LOG("GPIO%d reset pulse complete", gpio + 1);
    return AXP202_OK;
}

/**
 * @brief Check active power supply source
 */
int axp202_get_power_source(axp202_psu_t *psu)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint8_t status;
    int ret = axp202_read_register(AXP202_REG_POWER_STATUS, &status);
    if (ret != AXP202_OK) return ret;

    /* Bit definitions in POWER_STATUS register (0x00):
     * Bit 7: ACIN present (ACIN_PRES)
     * Bit 6: ACIN valid   (ACIN_VAL) - not used for source detection here
     * Bit 5: VBUS present (VBUS_PRES)
     * Bit 4: VBUS valid   (VBUS_VAL) - not used for source detection here
     * Priority: ACIN > VBUS > Battery
     */
    if (status & (1 << 7)) { // Check Bit 7 for ACIN presence
        *psu = AXP202_PSU_ACIN;
    } else if (status & (1 << 5)) { // Check Bit 5 for VBUS presence
        *psu = AXP202_PSU_USB;
    } else {
        *psu = AXP202_PSU_BAT;
    }

    return AXP202_OK;
}

/**
 * @brief Check if charging is active
 */
int axp202_is_charging(bool *charging)
{
    if (!axp202_state.initialized) {
        return AXP202_ERR_I2C;
    }

    uint16_t current;
    int ret = axp202_read_charge_current(&current);
    if (ret != AXP202_OK) return ret;

    *charging = (current > 0);
    return AXP202_OK;
}

/**
 * @brief Read raw I2C register value
 */
int axp202_read_register(uint8_t reg, uint8_t *value)
{
    int ret = ulp_lp_core_i2c_read(AXP202_I2C_ADDR, reg, value);
    if (ret != 0) {
        AXP202_ERROR("I2C read failed: reg=0x%02x", reg);
        return AXP202_ERR_I2C;
    }
    return AXP202_OK;
}

/**
 * @brief Write raw I2C register value
 */
int axp202_write_register(uint8_t reg, uint8_t value)
{
    int ret = ulp_lp_core_i2c_write(AXP202_I2C_ADDR, reg, value);
    if (ret != 0) {
        AXP202_ERROR("I2C write failed: reg=0x%02x, value=0x%02x", reg, value);
        return AXP202_ERR_I2C;
    }
    return AXP202_OK;
}

/**
 * @brief Print AXP202 status to console
 */
void axp202_print_status(void)
{
    if (!axp202_state.initialized) {
        AXP202_LOG("AXP202 not initialized");
        return;
    }

    AXP202_LOG("=== AXP202 Status ===");

    /* LDO status */
    AXP202_LOG("LDOs: LDO2=%s, LDO3=%s, LDO4=%s",
        (axp202_state.ldo_status & AXP202_LDO2_MASK) ? "ON" : "OFF",
        (axp202_state.ldo_status & AXP202_LDO3_MASK) ? "ON" : "OFF",
        (axp202_state.ldo_status & AXP202_LDO4_MASK) ? "ON" : "OFF");

    /* GPIO status */
    AXP202_LOG("GPIOs: GPIO1=%s, GPIO2=%s, GPIO3=%s",
        (axp202_state.gpio_status & 0x01) ? "HIGH" : "LOW",
        (axp202_state.gpio_status & 0x02) ? "HIGH" : "LOW",
        (axp202_state.gpio_status & 0x04) ? "HIGH" : "LOW");

    /* Battery info */
    uint16_t voltage;
    if (axp202_read_battery_voltage(&voltage) == AXP202_OK) {
        AXP202_LOG("Battery: %u mV", voltage);
    }

    uint16_t current;
    if (axp202_read_charge_current(&current) == AXP202_OK) {
        AXP202_LOG("Charge current: %u mA", current);
    }

    axp202_psu_t psu;
    if (axp202_get_power_source(&psu) == AXP202_OK) {
        const char *psu_name[] = {"AC-IN", "USB", "Battery"};
        AXP202_LOG("Power source: %s", psu_name[psu]);
    }
}

