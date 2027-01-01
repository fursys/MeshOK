# PINOUT — Конфигурация GPIO ESP32-P4

**Последнее обновление:** 2026-12-31 (актуализировано под схему в `Hardware/`)
**Источник пинов в прошивке:** `components/board_config/include/pins_config.h`
**Схемы устройства в репозитории:** проект KiCad несущей платы — `Hardware/Schematic/KiCad/MeshOK_ESP32-P4.kicad_pro` (`.kicad_sch`, `.kicad_pcb`), PDF схемы — `Hardware/Schematic/MeshOK_ESP32-P4_Schematic.pdf`.
**Два уровня схем (оба относятся к одному устройству, но к разным уровням сборки):**
- **PNG в `Hardware/Schematic/ESP_module/` — внутренние схемы модуля `JC-ESP32P4-M3`** (производитель Guition): `2_ESP32P4.png` — чип P4 внутри модуля, `3_ESP32-C6.png` — чип C6 внутри модуля, `1_PWR.png` — питание модуля и 4 разъёма-схемы его 80 внешних выводов.
- **`Hardware/Schematic/KiCad/` — схема и PCB несущей платы**, на которой стоит этот модуль (`U1`, символ модуля `JC-ESP32P4-M3` на 80 выводов).
**Примечание:** актуальная схема в `Hardware/` уже учитывает исправления `FRAM_CS` (подключён к паду модуля на `GPIO6`, а не `GPIO1`) и внешней подтяжки `C6_CHIP_PU` через `R21` (10 кОм) к `GND`. При самостоятельных переделках схемы любые изменения пинов/питания должны подтверждаться сверкой с кодом (`pins_config.h`) и измерениями на плате.

**Подтверждённые внутренние связи внутри модуля (по листам модуля `Schematic/`):**
- `C6_CHIP_PU` — общая цепь между **P4 `GPIO54`** (`2_ESP32P4.png`: на выводе `GPIO54` метка `C6_CHIP_PU`) и **C6 `CHIP_PU` (пин 4)** (`3_ESP32-C6.png`); на листе C6 внешних резисторов подтяжки на ней не показано. Этот же сигнал выведен на внешний вывод модуля `GPIO54` (в символе KiCad модуля — пад 74, название вывода `GPIO54`).
- **SDIO C6 внутри модуля:** пины `SDIO_DATA3..0, SDIO_CLK, SDIO_CMD` чипа C6 имеют сетевые метки `SD2_D3..D0, SD2_CLK, SD2_CMD` (`3_ESP32-C6.png`), и эти же метки `SD2_*` стоят на **P4 GPIO14, 15, 16, 17, 18, 19** (`2_ESP32P4.png`). То есть канал Wi-Fi/BLE ESP-Hosted идёт внутри модуля по SDIO на P4 GPIO14–19 (эти GPIO поэтому не выведены на внешние контакты модуля). Наружу модуля дополнительно выведены `C6_U0RXD`, `C6_U0TXD` и `C6_IO9` (пады модуля 16, 17, 18).
- **`C6_IO2` внутри модуля:** на листе C6 метка `C6_IO2` стоит на `GPIO2` чипа C6, а на листе P4 метка `C6_IO2` стоит на `GPIO6` P4 — то есть **C6 `GPIO2` внутри модуля электрически соединён с P4 `GPIO6`**.

**Подтверждённые соединения и ограничения несущей платы:**
- **Полярность `C6_CHIP_PU` и фактические замеры (подтверждены пользователем 2026-12-29):**
  - На несущей плате `C6_CHIP_PU` **подтянута к GND через резистор `R21` 10 кОм (pull-down)** — резистор `R21` уже учтён в схеме KiCad в `Hardware/` и в Gerber-файлах. (В ранних ревизиях платы могла стоять подтяжка 10 кОм к `ESP_3V3` — для такой старой платы требуется аппаратная переделка pull-down к GND, иначе C6 не уходит в сброс.)
  - Логика управления после переделки: `C6_CHIP_PU` активен высоким → **`GPIO54 = 1` (HIGH) = включить/выпустить C6 из сброса**, **`GPIO54 = 0` (LOW) = удерживать C6 в аппаратном сбросе**. При плавающем GPIO54 (старт питания, ресет, deep sleep без активного выхода) внешний pull-down 10 кОм сам удерживает линию в **LOW** и стоит **0 мА тока** в цепи подтяжки.
  - **Прошивка:** при выключенном Wi-Fi/BLE (`!CONFIG_APP_WIFI_BLE_ENABLE`) `main/main.cpp` настраивает `GPIO54` (`PIN_C6_RESET`) как выход в `0` (внутренние pull отключены, опора — внешний pull-down 10 кОм) и тем самым держит C6 в сбросе.
- **Удержание C6 в сбросе во сне и ревизия P4:** в `sdkconfig` ревизия P4 `< v3` (`CONFIG_ESP32P4_REV_MIN_FULL=1`), на которой программный `gpio_hold_en` для GPIO48–54 в deep sleep не работает (регистр hold в домене `HP_SYSTEM` обесточен). Внешний **pull-down `R21` к GND** решает эту проблему аппаратно: ему не нужен активный выход P4 во сне, pull-down удерживает линию LOW во сне без программного hold.
- **Влияние включённого C6 на FRAM (`GPIO6`):** внутри модуля C6 `GPIO2` (`C6_IO2`) соединён с P4 `GPIO6`, а P4 `GPIO6` — это `FRAM_CS` внешней FRAM. Когда C6 удерживается в настоящем сбросе (`C6_CHIP_PU = 0`), его `GPIO2` находится в высокоимпедансном состоянии и шине SPI/FRAM CS не мешает. При включении Wi-Fi в будущем поведение C6 на линии `C6_IO2` нужно учитывать отдельно.
**Разрешение дисплея:** 480x800

---

## Распределение пинов

| GPIO | Функция | Домен | Тип | Назначение |
|------|---------|-------|-----|------------|
| 0 | BUZZER | HP | Output | Звуковой buzzer |
| 1 | DS3231_SQW | LP | Input | DS3231N RTC 1Hz SQW |
| 2 | LP_MOSI | LP | Output | Shared SPI MOSI для LP-устройств |
| 3 | LP_MISO | LP | Input | Shared SPI MISO для LP-устройств |
| 4 | LP_SCK | LP | Output | Shared SPI Clock для LP-устройств |
| 5 | LORA_CS | LP | Output | LoRa HT-RA62 Chip Select |
| 6 | FRAM_CS | LP | Output | FRAM chip select |
| 7 | LORA_DIO1 | LP | Input | LoRa DIO1 interrupt |
| 8 | LORA_BUSY | LP | Input | LoRa BUSY status |
| 9 | POWER_IRQ | HP | Input | AXP202 IRQ |
| 10 | GPS_RX | HP | Input | GPS UART RX |
| 11 | GPS_TX | HP | Output | GPS UART TX |
| 12 | LP_SDA | LP | Bidir | AXP202 Low-Power I2C SDA |
| 13 | LP_SCL | LP | Bidir | AXP202 Low-Power I2C SCL |
| 20 | TOUCH_INT | HP | Input | GT911 Touch interrupt |
| 21 | TOUCH_RST | HP | Output | GT911 Touch reset |
| 22 | LCD_RST | HP | Output | Сброс дисплея |
| 23 | LCD_BACKLIGHT_PWM | HP | PWM | Подсветка дисплея |
| 26 | TOUCH_I2C_SCL | HP | Bidir | GT911 I2C Clock |
| 27 | TOUCH_I2C_SDA | HP | Bidir | GT911 I2C Data |
| 28 | RTC_RST | HP | Output | DS3231N RTC reset (через AXP202) |
| 29 | RTC_INT | HP | Input | DS3231N interrupt |
| 39-44 | SDIO | HP | Mixed | SD card 4-bit SDIO (D0–D3, CLK, CMD) |
| 50 | LCD_ENABLE | HP | Output | Питание дисплея (TPS22918, active HIGH) |
| 54 | C6_CHIP_PU (в коде `PIN_C6_RESET`) | HP | Output | Управление `CHIP_PU` C6: `1` = включить C6, `0` = сброс C6. Внешний pull-down `R21` 10 кОм на GND — при плавающем пине и сне держит C6 в сбросе |

---

## Домены

### LP (Low-Power) Core
- ULP RISC-V сопроцессор (~20 MHz)
- Работает независимо от HP-core
- LP SPI для LoRa HT-RA62 и FRAM
- LP I2C для AXP202
- GPIO 0-15 (LP_GPIO)

### HP (High-Performance) Core
- Основной процессор ESP32-P4 (360 MHz)
- Управляет дисплеем, тачскрином, GPS, RTC, SD-картой
- FreeRTOS

---

## Шины

### LP SPI (LoRa + FRAM)
```
GPIO4  (SCK)   → SX1262 + FRAM SCK
GPIO2  (MOSI)  → SX1262 + FRAM MOSI
GPIO3  (MISO)  → SX1262 + FRAM MISO
GPIO5  (CS)    → SX1262 NSS
GPIO6  (CS)    → FRAM CS
GPIO7  (DIO1)  → SX1262 DIO1 (interrupt)
GPIO8  (BUSY)  → SX1262 BUSY
```

**Примечание:** LoRa RST не подключён (NC). Для сброса использовать AXP202 GPIO3.

### LP I2C (AXP202)
```
GPIO12 (SDA) → AXP202 SDA
GPIO13 (SCL) → AXP202 SCL
I2C Address: 0x34
Скорость: 100 kHz
```

**AXP202 функции:**
- Питание: LDO2/LDO3 (уточнять назначение по схеме платы перед переключением; DCDC3 = питание ESP32-P4 3.3 В, отключать нельзя). **SD здесь НЕ питается** — SD питается от внутреннего `ESP_LDO_VO4` ESP32-P4.
- GPIO для сброса: GPIO1 (RTC_RST), GPIO2 (GPS_RST), GPIO3 (LORA_RST, NC)
- Мониторинг батареи (ADC), контроль зарядки
- IRQ на GPIO9

### HP I2C (GT911 Touch)
```
GPIO26 (SCL) → GT911 SCL
GPIO27 (SDA) → GT911 SDA
Address: 0x5D (configurable)
Interrupt: GPIO20
Reset: GPIO21 (active LOW)
```

### SD Card (4-bit SDIO)
```
GPIO39 (D0)  → SD_D0
GPIO40 (D1)  → SD_D1
GPIO41 (D2)  → SD_D2
GPIO42 (D3)  → SD_D3
GPIO43 (CLK) → SD_CLK
GPIO44 (CMD) → SD_CMD
Питание: ESP_LDO_VO4 (канал 4 внутреннего LDO ESP32-P4, НЕ AXP202). Управляет только mc_sd_power через sd_pwr_ctrl_new/del_on_chip_ldo; mount/unmount только на storage_task (MOUNT_SD/UNMOUNT_SD). Перед выключением VO4 (или перед сном при VO4_OFF_IN_SLEEP) GPIO39–44 сбрасываются в floating без подтяжек.
```

### Дисплей
```
GPIO50 (LCD_ENABLE)      → TPS22918 (active HIGH)
GPIO22 (LCD_RST)         → Reset (active LOW)
GPIO23 (LCD_BACKLIGHT)   → PWM подсветка
Интерфейс: MIPI-DSI (встроенный контроллер P4)
```

### GPS (ATGM336H1)
```
GPIO10 (RX)  ← GPS TX
GPIO11 (TX)  → GPS RX
Питание: **отдельная линия питания от AXP202** (подтверждено пользователем 2026-12-29; GPS можно программно обесточивать через AXP202 — например на время стендовой отладки FTDI по этому UART). Точный номер LDO-канала AXP202 перед включением в коде подтвердить замером на плате (не полагаться на старую запись LDO3 без замера; управление AXP202 — только строгий Read-Modify-Write, не трогать DCDC3/DCDC2/EXTEN/bit7). UART-дебаг FTDI (`MESHOK_LP_UART_DBG_CMD=y`) использовать ТОЛЬКО при выключенном питании GPS: парсер LP принимает ASCII-цифры `'0'..'6'` и при включённом GPS поток NMEA вызовет ложные команды сна/wake. Для профиля с GPS собирать с `MESHOK_LP_UART_DBG_CMD=n` (LP UART0 не инициализируется отладкой — под будущий GPS-драйвер на 9600 бод или скорость вашего модуля).
Сброс: AXP202 GPIO2
Baud: 9600
```

### RTC (DS3231N)
```
GPIO1  (SQW)   → DS3231N 1 Гц square wave output (через RTC_GPIO / XTAL_32K_N)
GPIO28 (RST)   → Сброс RTC через AXP202 GPIO1 (опосредованно)
GPIO29 (INT)   → DS3231N interrupt (не используется в текущей прошивке)
Питание: резервная батарея (независимое)
I2C: AXP202 operates as I2C bridge → DS3231N (адрес 0x68)
```

**Примечание:** SQW 1Гц на GPIO1 используется LP-core для обновления `lp_timestamp` (UNIX time) в shared memory без I2C запросов к RTC.

---

## Совместимость (алиасы)

```c
#define LCD_RST           PIN_LCD_RST
#define LCD_LED           PIN_NC
#define DISPLAY_PWR_GPIO  PIN_LCD_ENABLE
#define DISPLAY_PWR_ACTIVE_HIGH  PIN_LCD_ENABLE_ACTIVE_HIGH
#define TP_I2C_SDA        PIN_TOUCH_I2C_SDA
#define TP_I2C_SCL        PIN_TOUCH_I2C_SCL
#define TP_RST            PIN_TOUCH_RST
#define TP_INT            PIN_TOUCH_INT
```

---

## Критические замечания

- НЕ переопределять GPIO2-5 (LP SPI — LoRa + FRAM)
- НЕ переопределять GPIO12-13 (LP I2C — AXP202)
- НЕ переопределять GPIO26-27 (HP I2C — Touch)
- LoRa RST не подключён — использовать AXP202 GPIO3 при необходимости
