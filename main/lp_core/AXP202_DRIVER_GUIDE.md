# AXP202 Power Management Driver Guide

## Overview

The AXP202 is a comprehensive power management IC (PMIC) that provides:
- **LDO outputs**: Regulated power for peripherals (LoRa, GPS, SD Card)
- **GPIO reset outputs**: Control reset signals for connected devices
- **Battery monitoring**: Real-time voltage and charging current
- **Power supply detection**: Identifies AC-IN, USB, or battery power

## Hardware Configuration

### I2C Interface
```
GPIO12 (SDA) ←→ AXP202 SDA
GPIO13 (SCL) ←→ AXP202 SCL
I2C Address: 0x34
Voltage: 3.3V (pull-ups already on module)
```

### LDO Outputs
Питание SD-карты — **НЕ от AXP202**, а от внутреннего `ESP_LDO_VO4` (канал 4 LDO ESP32-P4, управляется на HP через `sd_pwr_ctrl`). Маски регистра `0x12` строго по даташиту стр. 33: LDO2=`BIT(2)`, LDO3=`BIT(6)`, LDO4=`BIT(3)`, DCDC3=`BIT(1)` (питание P4!), DCDC2=`BIT(4)`, EXTEN=`BIT(0)`.

| LDO (канал PMIC) | Бит в `0x12` | Старые заметки по периферии | Статус назначения |
|-----|-----|-------|-------|
| LDO2 (`AXP202_LDO2=2`) | BIT2 (`0x04`) | LoRa HT-RA62 | Сверить со схемой платы перед любым переключением |
| LDO3 (`AXP202_LDO3=3`) | BIT6 (`0x40`) | GPS ATGM336H1 | Сверить со схемой платы перед любым переключением |
| LDO4 (`AXP202_LDO4=4`) | BIT3 (`0x08`) | НЕ SD Card! | Назначение на плате уточняется по схеме; для питания SD не используется |

### GPIO Outputs
| GPIO | Device | Signal | Usage | Initial State |
|------|--------|--------|-------|----------------|
| GPIO1 | DS3231N RTC | RTC_RST | Active HIGH reset | HIGH (normal) |
| GPIO2 | GPS ATGM336H1 | GPS_RST | Active HIGH reset | HIGH (normal) |
| GPIO3 | LoRa (optional) | LORA_RST | Active HIGH reset | HIGH (normal) - **NOT CONNECTED** in current hardware |

### Power IRQ
- **GPIO9** (HP-core): Active when charging state changes or battery alerts occur
- Monitored by HP-core interrupt handler

---

## Software Integration

### 1. Include the Driver

```c
#include "axp202_driver.h"
```

### 2. Initialize in LP-core Main

```c
void app_main(void)
{
    /* Initialize AXP202 */
    int ret = axp202_init();
    if (ret != AXP202_OK) {
        ulp_lp_core_printf("AXP202 init failed: %d\n", ret);
        return;
    }
    
    /* Now ready to control power and reset */
    // ...
}
```

### 3. Control Device Power

#### Enable LoRa Power
```c
/* Turn on LoRa module power supply */
axp202_ldo_enable(AXP202_LDO2);
```

#### Disable GPS Power
```c
/* Turn off GPS module power supply */
axp202_ldo_disable(AXP202_LDO3);
```

#### Check if SD Card Power is On
```c
bool sd_powered;
/* SD питание НЕ через axp202_ldo_*: SD на ESP_LDO_VO4; чтение LDO4 PMIC только для его собственного канала */
axp202_ldo_is_enabled(AXP202_LDO4, &ldo4_pmic_state);
if (sd_powered) {
    ulp_lp_core_printf("SD Card is powered\n");
}
```

### 4. Reset Connected Devices

#### Reset RTC via AXP202
```c
/* Configure GPIO1 as output (required once) */
axp202_gpio_set_output_mode(AXP202_GPIO1);

/* Perform reset: LOW → 10ms → HIGH → 10ms */
axp202_gpio_reset_pulse(AXP202_GPIO1, 10);  /* 10ms pulse width */
```

#### Reset GPS Module
```c
/* Configure GPIO2 as output */
axp202_gpio_set_output_mode(AXP202_GPIO2);

/* Perform reset */
axp202_gpio_reset_pulse(AXP202_GPIO2, 10);
```

#### Reset LoRa (Optional - Not Connected in Current Hardware)
```c
#if PIN_LORA_RST >= 0
/* Configure GPIO3 as output */
axp202_gpio_set_output_mode(AXP202_GPIO3);

/* Perform reset */
axp202_gpio_reset_pulse(AXP202_GPIO3, 10);
#endif
```

### 5. Monitor Battery Status

#### Read Battery Voltage
```c
uint16_t voltage_mv;
if (axp202_read_battery_voltage(&voltage_mv) == AXP202_OK) {
    ulp_lp_core_printf("Battery: %u mV\n", voltage_mv);
}
```

#### Read Charging Current
```c
uint16_t current_ma;
if (axp202_read_charge_current(&current_ma) == AXP202_OK) {
    ulp_lp_core_printf("Charging: %u mA\n", current_ma);
}
```

#### Check if Charging
```c
bool charging;
if (axp202_is_charging(&charging) == AXP202_OK) {
    if (charging) {
        ulp_lp_core_printf("Device is charging\n");
    }
}
```

#### Detect Power Source
```c
axp202_psu_t psu;
if (axp202_get_power_source(&psu) == AXP202_OK) {
    const char *sources[] = {"AC-IN", "USB", "Battery"};
    ulp_lp_core_printf("Power source: %s\n", sources[psu]);
}
```

### 6. Debug / Status Reporting

```c
/* Print complete AXP202 status */
axp202_print_status();
```

Output example:
```
[AXP202] === AXP202 Status ===
[AXP202] LDOs: LDO2=ON, LDO3=ON, LDO4=ON
[AXP202] GPIOs: GPIO1=HIGH, GPIO2=HIGH, GPIO3=HIGH
[AXP202] Battery: 4100 mV
[AXP202] Charge current: 500 mA
[AXP202] Power source: USB
```

---

## Typical Power Management Workflow

### Device Startup (LP-core main)
```c
void app_main(void)
{
    /* Initialize power IC */
    axp202_init();
    
    /* Enable critical power supplies */
    axp202_ldo_enable(AXP202_LDO2);  /* LoRa always on */
    /* НЕ ВЫЗЫВАТЬ для SD: SD на ESP_LDO_VO4; axp202_ldo_* управляет только одноимённым LDO PMIC */
    
    /* GPS can be controlled dynamically */
    axp202_ldo_disable(AXP202_LDO3); /* Disabled by default for power saving */
    
    /* Reset critical devices */
    axp202_gpio_set_output_mode(AXP202_GPIO1);
    axp202_gpio_reset_pulse(AXP202_GPIO1, 10);
    
    /* Main LoRa/mesh loop */
    // ...
}
```

### Low-Power Sleep Sequence (HP-core → LP-core)
```c
/* HP-core requests sleep */
void request_lp_sleep(void)
{
    /* Signal LP-core to prepare for sleep */
    meshcore_shared.lp_cmd = LP_CMD_SLEEP;
    
    /* LP-core responds in its main loop */
}

/* LP-core sleep handler */
void handle_lp_sleep(void)
{
    /* Disable non-critical power supplies */
    axp202_ldo_disable(AXP202_LDO3);  /* GPS off */
    
    /* Keep LoRa powered for wake-up on DIO1 */
    axp202_ldo_enable(AXP202_LDO2);
    
    /* Enter light sleep - LoRa DIO1 wakes core */
    ulp_lp_core_gpio_wakeup_enable(SX_PIN_DIO1, LP_IO_INTR_POSEDGE);
    ulp_lp_core_light_sleep_enter();
}
```

### Device Resets on Demand
```c
/* Reset GPS module and reinitialize */
void gps_reinit(void)
{
    /* Power off */
    axp202_ldo_disable(AXP202_LDO3);
    axp202_delay_ms(100);
    
    /* Reset via GPIO2 */
    axp202_gpio_set_output_mode(AXP202_GPIO2);
    axp202_gpio_reset_pulse(AXP202_GPIO2, 10);
    
    /* Power back on */
    axp202_ldo_enable(AXP202_LDO3);
    axp202_delay_ms(500);  /* GPS startup time */
}
```

---

## Return Codes

| Code | Meaning | Action |
|------|---------|--------|
| `AXP202_OK` (0) | Success | Continue |
| `AXP202_ERR_I2C` (-1) | I2C communication error | Check GPIO12/13 connection, pull-ups |
| `AXP202_ERR_INVALID_PARAM` (-2) | Invalid parameter (e.g., LDO > 4) | Fix function call |
| `AXP202_ERR_TIMEOUT` (-3) | Operation timeout | Retry or restart device |

---

## ADC Conversion Formulas

### Battery Voltage (12-bit ADC)
```
Raw = (MSB << 4) | (LSB & 0x0F)
Voltage [mV] = Raw * 1.1
Range: 0 - 4500 mV
Resolution: ~1.1 mV per LSB
```

### Charging Current (12-bit ADC)
```
Raw = (MSB << 4) | (LSB >> 4)
Current [mA] = Raw * 0.625
Range: 0 - 3000 mA
Resolution: ~0.6 mA per LSB
```

---

## Power Consumption Savings

### Estimated Power Draw (per device with LDO)
| Device | Idle | Active | Notes |
|--------|------|--------|-------|
| LoRa HT-RA62 | 0.5 mA (sleep) | 50-100 mA (TX/RX) | LDO2 - controlled by LP-core |
| GPS ATGM336H1 | 0 mA (off) | 30-50 mA (fix) | LDO3 - disable when not tracking |
| SD Card | — | — | ESP_LDO_VO4 (ESP32-P4 LDO ch4) — НЕ через axp202_ldo_* |
| AXP202 PMIC | ~5 mA (typical) | ~5 mA | Always powered |

### Power Management Strategy
1. **LoRa (LDO2)**: Keep enabled - provides RF coverage even during LP-core sleep
2. **GPS (LDO3)**: Enable only when location needed - ~20-30mW savings when off
3. **SD Card**: питается от `ESP_LDO_VO4` ESP32-P4 (не от AXP202 LDO4); не использовать `axp202_ldo_*` для управления SD

---

## Testing Checklist

- [ ] I2C communication verified (read chip ID: 0x24)
- [ ] All LDOs measure ~3.3V output when enabled
- [ ] GPIO outputs measure HIGH (~3.3V) or LOW (~0V)
- [ ] Battery voltage readback matches external meter ±5%
- [ ] RTC responds to GPIO1 reset pulse
- [ ] GPS responds to GPIO2 reset pulse
- [ ] Charging current changes when USB connected
- [ ] Device can wake from sleep on LoRa DIO1 interrupt

---

## Datasheet Reference

See `Datasheet/AXP202 Datasheet_v1.0_en.pdf` for:
- Complete register definitions (0x00-0xFF)
- Electrical specifications
- I2C communication protocol
- Timing diagrams
- LDO voltage adjustment

Key sections:
- Register Map: Table 4-1
- LDO Output Voltage: Table 5-1
- GPIO Control Registers: 0x92-0x97
- Power Status Register: 0x00

