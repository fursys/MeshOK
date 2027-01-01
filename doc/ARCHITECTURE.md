# MeshOK ESP-P4: Архитектура проекта

**Дата обновления:** 2026-06-02
**ESP-IDF:** v6.0.1
**Платформа:** собственная несущая плата MeshOK на модуле JC-ESP32P4-M3 (ESP32-P4 + ESP32-C6 внутри модуля), схема и PCB — в `Hardware/`

---

## 1. Обзор

MeshOK ESP-P4 — это mesh-терминал для автономной связи в удалённых районах на базе протокола MeshCore. Устройство построено на ESP32-P4 с двухъядерной архитектурой: высокопроизводительное ядро (HP-core) управляет UI и периферией, а энергоэффективное ядро (LP-core/ULP RISC-V) обеспечивает непрерывный приём LoRa-пакетов 24/7.

### Ключевые особенности
- **Двухъядерная архитектура**: HP-core (360 MHz) + LP-core (~20 MHz ULP RISC-V)
- **Непрерывный приём LoRa**: LP-core принимает пакеты даже когда HP-core в Deep Sleep
- **FRAM-хранилище**: MB85RS2MT (256 КБ) для контактов, ключей, буфера сообщений
- **Автоматические ACK**: LP-core отправляет ACK без пробуждения HP-core
- **Интерфейс**: дисплей ST7701 480x800 (MIPI-DSI), тач GT911 (I2C)
- **Wi-Fi/BLE:** по умолчанию отключены (ESP32-C6 внутри модуля удерживается в сбросе через `GPIO54` и внешний pull-down `R21`)
- **GPS**: ATGM336H1, SD-карта, AXP202 PMIC, DS3231N RTC

---

## 2. Двухъядерная архитектура

```
┌──────────────────────────────────────────────────────────────────────┐
│                        ESP32-P4 SoC                                 │
│                                                                     │
│  ┌─────────────────────────┐      ┌──────────────────────────┐     │
│  │     HP-core (360 MHz)   │      │   LP-core (~20 MHz ULP)  │     │
│  │                         │      │                          │     │
│  │  • LVGL UI (480x800)    │      │  • SX1262 LoRa driver    │     │
│  │  • SD карта (SDIO)      │      │  • Фильтрация пакетов    │     │
│  │  • BLE (через C6/SDIO)  │      │  • Дедупликация          │     │
│  │  • Криптография (ECDH)  │      │  • FRAM доступ (SPI)     │     │
│  │  • MeshCore протокол    │      │  • ACL индекс            │     │
│  │  • NVS storage          │      │  • ACK генерация         │     │
│  │  • FreeRTOS             │      │  • AXP202 / RTC          │     │
│  │                         │      │  • Sleep button          │     │
│  │  Deep Sleep (выключен)  │      │  Работает всегда         │     │
│  └─────────────────────────┘      └──────────────────────────┘     │
│           │                                  │                      │
│           └──────── Shared Memory ──────────┘                      │
│              (6 KB ring buffer + управление)                        │
└──────────────────────────────────────────────────────────────────────┘

Внутри модуля `JC-ESP32P4-M3` находится сопроцессор ESP32-C6 (`CHIP_PU` соединён с `GPIO54` P4). В текущей конфигурации Wi-Fi/BLE отключены: P4 удерживает `GPIO54` в `0` (плюс внешний резистор `R21` 10 кОм на GND), поэтому C6 находится в аппаратном сбросе и не потребляет ток. Перед включением Wi-Fi/BLE в будущем потребуется учитывать внутреннюю связь `C6 GPIO2` с `P4 GPIO6` (линией `FRAM_CS` внешней FRAM) — см. `doc/PINOUT.md`.
```

---

## 3. Режимы работы

### 3.1. Low Power Mode (режим сна)
- HP-core в Deep Sleep, LP-core активен
- LP-core принимает и фильтрует LoRa-пакеты
- Трёхуровневая буферизация: RAM (2 КБ) → FRAM (224 КБ) → SD (через dump-буфер 2 КБ)
- Массовый сброс RAM→FRAM (`flush_ram_to_fram`) при заполнении RAM
- Проактивное пробуждение HP-core при заполнении обоих буферов
- LP-core самостоятельно отправляет ACK на TXT_MSG
- ECDH-секреты предвычислены HP-core перед сном
- Дисплей и подсветка выключены
- Потребление: ~5-10 мА (LP-core + SX1262 RX)

### 3.2. Active Mode
- Запускается по кнопке SLEEP или при переполнении буфера
- Дисплей, подсветка, SD-карта активны
- Сообщения из LP-буфера переносятся на SD-карту
- LP-core продолжает приём и фильтрацию
- Потребление: ~200-400 мА

### 3.3. Headless Mode (фоновая обработка)
- HP-core просыпается по WAKEUP_REASON_BUFFER_FULL или WAKEUP_REASON_NEW_CONTACT
- Дисплей и тач-сенсор НЕ включаются
- HP-core выкачивает пакеты, вычисляет ECDH, обновляет FRAM и засыпает
- Экономит до 90% энергии по сравнению с полным Active Mode

### 3.4. Переход в сон
1. Пользователь нажимает SLEEP
2. HP-core предвычисляет ECDH-секреты для контактов
3. Записывает таблицу в shared memory
4. Отключает дисплей, засыпает в Deep Sleep
5. LP-core продолжает приём

---

## 4. Файловая структура проекта

```
MeshOK_ESP_P4/
├── main/
│   ├── main.cpp                    # Точка входа HP-core, инициализация
│   ├── meshcore_shared.h           # Layout shared memory (LP ↔ HP), константы протокола
│   ├── meshcore_storage.c/h        # Хранение контактов/сообщений на SD
│   ├── meshcore_manager.c/h        # IPC bridge HP ↔ LP, drain task
│   ├── meshcore_crypto_shared.h    # MC_MASTER_KEY для шифрования секретов
│   ├── sleep_manager.c/h           # Управление Deep Sleep
│   ├── i2c_scanner.cpp             # Утилита I2C scan
│   ├── fonts/                      # Криллические шрифты для LVGL
│   ├── include/mc_fonts.h          # Заголовки шрифтов
│   └── lp_core/                    # Прошивка LP-core (ULP RISC-V)
│       ├── lp_core_meshcore.c      # Главный цикл LP-core (WFI + обработка событий)
│       ├── lp_core_sx1262.c/h      # Драйвер SX1262 (SPI)
│       ├── lp_core_fram.c/h        # Драйвер FRAM MB85RS2MT
│       ├── lp_core_acl.c/h         # ACL: индексация, поиск, pending pipeline
│       ├── lp_core_sleep_btn.c     # Обработка кнопки SLEEP
│       ├── lp_crypto.c/h           # SHA256, AES-128-ECB, HMAC-SHA256
│       ├── axp202_driver.c/h       # Драйвер AXP202 PMIC (I2C)
│       ├── ds3231m_driver.c/h      # Драйвер DS3231N RTC (I2C)
│       └── sx1262_regs.h           # Регистры и команды SX1262
├── components/
│   ├── apps/
│   │   ├── meshcore/               # Приложение MeshCore (UI)
│   │   │   ├── MeshCoreApp.cpp     # Главный класс приложения
│   │   │   ├── ChannelSource.cpp   # Источник данных каналов
│   │   │   ├── ContactSource.cpp   # Источник данных контактов
│   │   │   ├── ChatBubble.cpp/h    # Рендер сообщений
│   │   │   ├── ChatWindow.cpp/h    # Окно чата
│   │   │   ├── ContactsListModule.cpp # Модуль списка контактов
│   │   │   ├── ChannelRenderer.cpp # Рендер каналов
│   │   │   └── ...                 # Другие UI-модули
│   │   └── setting/                # Настройки устройства
│   ├── ed25519/                    # Ed25519 криптография
│   └── board_config/               # Конфигурация платы
├── common_components/bsp_extra/    # Расширенный BSP
├── managed_components/             # ESP-IDF Component Manager
├── doc/                            # Документация проекта
├── sdkconfig                       # Конфигурация ESP-IDF
├── sdkconfig.defaults              # Значения по умолчанию
├── partitions.csv                  # Таблица разделов
├── pins_config.h                   # Конфигурация GPIO
├── CMakeLists.txt                  # Конфигурация сборки
└── idf_component.yml               # Зависимости компонентов
```

---

## 5. Структуры данных Shared Memory

См. подробности в [SHARED_MEMORY.md](SHARED_MEMORY.md).

Основная структура `meshcore_shared_t` находится в LP RAM и доступна обоим ядрам:

```
meshcore_shared_t:
├── Configuration (HP → LP):  identity_hash, channel_hashes, lora_config
├── Status (LP → HP):         wakeup_reason, rx_packet_count, filtered_count
├── TX Command (HP → LP):     command, tx_packet[255]
├── Watchdog / [DIAG]:        lp_tx_step, lp_loop_count, crash info (+ [DIAG] блок по флагу)
├── ACL System:               lp_acl_index[256], lp_acl_cmd_data[65]
├── Dedup Table:              lp_dedup_table[64][8]
├── AXP202 Mailbox:           command, battery_voltage, charging
├── RTC Mailbox:              command, time fields
├── Ring Buffer:              buf_head, buf_tail, buffer[2048]
├── Dump Buffer:              dump_state, dump_msg_count, dump_buffer[2048]
└── FRAM Buffer Metadata:     fram_msg_initialized, fram_msg_count
```

---

## 6. IPC: Межъядерное взаимодействие

### 6.1. HP → LP (команды)
1. HP записывает команду и данные в `meshcore_shared_t.command`
2. HP вызывает `ulp_lp_core_sw_intr_trigger()` (PMU/SW interrupt)
3. LP просыпается, обрабатывает команду, сбрасывает `command = LP_CMD_NONE`

Доступные команды:
- `LP_CMD_NONE (0x00)` — нет команды
- `LP_CMD_TX_PACKET (0x01)` — передать tx_packet[] через LoRa
- `LP_CMD_RECONFIG (0x02)` — перечитать lora_config, перекалибровать SX1262
- `LP_CMD_DUMP_REQ (0x03)` — HP запрашивает заполнение dump-буфера
- `LP_CMD_ACL_WRITE (0x04)` — запись контакта в FRAM
- `LP_CMD_ACL_DELETE (0x05)` — удаление контакта из FRAM
- `LP_CMD_DUMP_DONE (0x06)` — завершение сессии перекачки

### 6.2. LP → HP (пробуждение)
1. LP записывает `wakeup_reason`
2. LP вызывает `ulp_lp_core_wakeup_main_processor()`
3. HP просыпается, обрабатывает, может снова заснуть

Причины пробуждения:
- `WAKEUP_REASON_NONE (0x00)` — нормальный старт
- `WAKEUP_REASON_BUFFER_FULL (0x01)` — буфер почти полон
- `WAKEUP_REASON_SLEEP_BUTTON (0x02)` — нажата кнопка SLEEP
- `WAKEUP_REASON_NEW_CONTACT (0x03)` — сообщение от нового контакта

### 6.3. Синхронизация (Lock-free)
- Однобайтовые volatile флаги — атомарны на bare-metal LP-core
- Кольцевой буфер: LP пишет buf_head, HP читает buf_tail
- Нет мьютексов/семафоров — не требуется на single-core bare-metal

### Шаблон mailbox для будущих мини-сервисов LP (контракт этапа 7, раздел 6.2 плана)

Сейчас пустые сервисы и резерв под их payload **не создаются**. Когда появится первый реальный сервис на LP, нужен отдельный mailbox (не смешивая с MeshCore `command`/`dump_*` и mailbox AXP202/RTC):

- заголовок `{service_id, opcode, request_seq, flags/status, len}` + inline-payload фиксированного малого размера в shared LP RAM (размер выделяется под конкретный сервис при его добавлении);
- на неизвестный `service_id`/`opcode` LP возвращает код ответа `UNSUPPORTED` (не сбрасывая и не занимая чужие команды);
- обработка в главном WFI-цикле LP состоит только из неблокирующих шагов с ограниченным временем на шаг (не задерживая приём LoRa/ACK и обработку кнопки);
- указатели на HP RAM запрещены — только оффсеты внутри выделенного mailbox в shared LP RAM;
- перед включением сервиса в релиз обязательна проверка `python3 tools/check_lp_memory.py` и контроль худшего стекового кадра (помним, что `.text` и `.bss` LP делят один резерв RAM со стеком).

---

---

## 7. Связанные документы

- [PINOUT.md](PINOUT.md) -- конфигурация GPIO
- [LP_CORE.md](LP_CORE.md) -- архитектура LP-core прошивки
- [SHARED_MEMORY.md](SHARED_MEMORY.md) -- карта разделяемой памяти
- [FRAM.md](FRAM.md) -- FRAM-хранилище и ACL
- [MESSAGE_FLOW.md](MESSAGE_FLOW.md) -- поток сообщений, IPC, трёхуровневая буферизация
- [BUILD_AND_FLASH.md](BUILD_AND_FLASH.md) -- сборка и прошивка
