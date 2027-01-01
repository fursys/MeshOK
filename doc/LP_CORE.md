
> **Обновление 2026-12-27 (после слияния веток, этап 0):** `CONFIG_ULP_COPROC_RESERVE_MEM = 30912`
> (поднят с `30000` после подтверждённого переполнения стека LP на пути RX→дешифрование/HMAC→ACK).
> Актуальная ёмкость стека LP от конца `.bss` до `__stack_top` = **2556 байт** в релизе с `LP_UART_DBG_CMD=y` и `LP_SHARED_DIAG=y` (**2908 Б** при `LP_SHARED_DIAG=n`)
> (при `LP_UART_DBG_TEST_INJ=y` — около 1580 Б, проверять отдельно). Реальные смещения всех полей
> `meshcore_shared_t` и `sizeof = 6208` (или `6128` при `LP_SHARED_DIAG=n`) — в таблице 1A файла `doc/SHARED_MEMORY.md` (контроль
> `_Static_assert` в `meshcore_shared.h` и скриптом `tools/check_lp_memory.py`). Отправка ACK на
> личные `TXT_MSG` полностью выполняется LP (`hp_core_active` вызов `lp_handle_txt_msg_ack` не
> блокирует; ACK на HP в `storage.c` отключён). `LP_CMD_DUMP_DONE (0x06)` в LP — no-op с общим
> сбросом `command = LP_CMD_NONE` (LP не управляет питанием SD; SD питается от `ESP_LDO_VO4` на HP).
> **Этап 7–8 уточнения:** LP отправляет ACK на личные `TXT_MSG` и при бодрствующем, и при спящем HP (путь `lp_handle_txt_msg_ack` не зависит от `hp_core_active`). Все записи `wakeup_reason` в LP идут через `lp_request_wakeup_reason()` с приоритетом `SLEEP_BUTTON`. FTDI команды `MESHOK_LP_UART_DBG_CMD=y` на LP UART0 (GPIO11 TX / GPIO10 RX, 115200): штатные `0`–`4` и `6`; тестовые `5`, `7`–`9` — только при `MESHOK_LP_UART_DBG_TEST_INJ=y` (default `n`). Поле `buf_msg_count` удалено из `meshcore_shared_t` во второй волне очистки (2026-12-29). FTDI код `4` доступен при `MESHOK_LP_SHARED_DIAG=y`.

# LP-Core Firmware — Архитектура

**Дата обновления:** 2026-06-02
**Платформа:** ESP32-P4 ULP RISC-V (~20 MHz)
**Язык:** C (bare-metal, без ОС)

---

## 1. Обзор

LP-core (Low Power core) — это ULP RISC-V сопроцессор ESP32-P4, который работает непрерывно, обеспечивая приём и фильтрацию LoRa-пакетов 24/7. Когда HP-core находится в Deep Sleep, LP-core продолжает работать автономно.

### Ответственность LP-core
- Управление SX1262 через LP SPI (непрерывный RX)
- Приём пакетов по DIO1 interrupt
- Фильтрация по хэшам (identity_hash, channel_hashes)
- Дедупликация (SHA256-based)
- ACL-проверка через FRAM (индекс в SRAM + записи в FRAM)
- Расшифровка TXT_MSG, генерация и отправка ACK
- Управление AXP202 PMIC (telemetry mailbox)
- Чтение DS3231N RTC (time mailbox)
- Обработка кнопки SLEEP
- Трёхуровневая буферизация сообщений (RAM → FRAM → SD)
- Проактивное мягкое пробуждение HP-core по свободному FRAM (< 8 КБ `LP_WAKE_FREE_FRAM_BYTES`) и тесной RAM внутри `store_packet` (пакет сохраняется до wake; физические дропы учитываются в `ring_full_drops`)

---

## 2. Модульная структура

```
main/lp_core/
├── lp_core_meshcore.c          # Главный цикл (WFI), инициализация, диспетчеризация
├── lp_core_sx1262.c/h          # Драйвер SX1262 (SPI commands, init, RX/TX)
├── lp_core_fram.c/h            # Драйвер FRAM MB85RS2MT (SPI read/write)
├── lp_core_acl.c/h             # ACL: индексация FRAM, поиск секретов, pending pipeline
├── lp_core_sleep_btn.c         # Обработка кнопки SLEEP (debounce)
├── lp_crypto.c/h               # SHA256, AES-128-ECB decrypt, HMAC-SHA256
├── axp202_driver.c/h           # AXP202 PMIC (I2C, LDO, battery, reset GPIO)
├── ds3231m_driver.c/h          # DS3231N RTC (I2C, read/write time, 1Hz SQW)
└── sx1262_regs.h               # Константы регистров и команд SX1262
```

LP-core **не имеет FreeRTOS** — это bare-metal firmware с главным циклом WFI.

---

## 3. Главный цикл (Interrupt-driven WFI)

LP-core использует полностью событийную модель. **LP_TIMER отключён** — все периодические задачи (watchdog, диагностика, RTC sync) выполняются в основном цикле по **1Hz SQW** от DS3231:

```c
// lp_core_meshcore.c — главный цикл (упрощённо)

int main(void) {
    // Инициализация
    sx1262_init();            // SX1262 → continuous RX
    fram_init();              // FRAM driver
    lp_acl_init(false);       // построить ACL индекс из FRAM
    axp202_init();            // PMIC
    ds3231m_init();           // RTC

    // LP_TIMER отключён — всё на 1Hz SQW
    ulp_lp_core_lp_timer_disable();

    while (1) {
        // Safe WFI: disable interrupts → check queue → WFI → enable interrupts
        asm volatile("csrci mstatus, 8");
        if (lp_queues_is_empty()) {
            asm volatile("wfi");
        }
        asm volatile("csrsi mstatus, 8");

        lp_loop_count++;

        // 1. 1Hz SQW от DS3231 (RTC tick, timestamp++, hourly RTC sync)
        if (lp_SQW_pulse) {
            lp_SQW_pulse = false;
            meshcore_shared.lp_timestamp++;
            // Hourly RTC sync (ds3231m_read_time → lp_timestamp)
            // Watchdog/диагностика (ранее на LP_TIMER)
        }

        // 2. HIGH-priority: DIO1 (LoRa RX/TX)
        while (lp_queue_pop_high(&event)) {
            if (event.type == LP_EVENT_RADIO_DIO1) {
                process_sx1262_irq();     // приём/передача
                lp_send_pending_ack();    // отложенный ACK
            }
        }

        // 3. NORMAL-priority: SW command, AXP IRQ, Timer
        if (lp_queue_pop_normal(&event)) {
            switch (event.type) {
            case LP_EVENT_SW_CMD:
                handle_command();         // HP→LP: TX, RECONFIG, DUMP_REQ, ACL_WRITE, DUMP_DONE
                lp_send_pending_ack();
                break;
            case LP_EVENT_POWER_IRQ:
                process_pek_short_press(); // кнопка SLEEP
                axp202_refresh_metrics();  // телеметрия
                break;
            default: break;
            }
        }
    }
}
```

### Двухуровневая очередь событий

| Уровень | Слоты | События | Push из |
|---------|-------|---------|---------|
| HIGH | 8 | `LP_EVENT_RADIO_DIO1` | `ulp_lp_core_lp_io_intr_handler()` (DIO1 posedge) |
| NORMAL | 16 | `LP_EVENT_SW_CMD`, `LP_EVENT_POWER_IRQ`, `LP_EVENT_TIMER`, `LP_EVENT_BUTTON` | `ulp_lp_core_sw_intr_handler()` (HP→LP), AXP IRQ |

### Источники пробуждения

| Источник | Тип | Приоритет | Назначение |
|----------|-----|-----------|------------|
| LP_IO (DIO1) | Posedge | HIGH | SX1262 RxDone / TxDone / CRC error |
| LP_IO (GPIO1/SQW) | Posedge | Main loop | DS3231N 1Hz → timestamp++, watchdog, hourly RTC sync |
| LP_IO (POWER_IRQ) | Negedge | NORMAL | AXP202 IRQ (PEK press, battery, charger) |
| LP_PMU/SW | Software int | NORMAL | Команда от HP-core → `LP_EVENT_SW_CMD` |

---

## 4. Приём пакетов (DIO1 → RxDone)

1. SX1262 получает пакет → DIO1 → posedge interrupt на LP-core
2. LP-core читает статус (`SX_GET_IRQ_STATUS`), проверяет RxDone
3. LP-core читает пакет из буфера SX1262 через `SX_READ_BUFFER`
4. LP-core парсит заголовок (route type, payload type)
5. LP-core проверяет фильтр (identity_hash, channel_hashes)
6. LP-core проверяет дедупликацию (SHA256 в lp_dedup_table)
7. LP-core проверяет ACL (lp_acl_get_secret из FRAM)
8. LP-core записывает в кольцевой буфер + запускает обработку ACK
9. При необходимости — пробуждает HP-core

---

## 5. Фильтрация пакетов

Алгоритм в `filter_packet()`:

```c
uint8_t header = raw[0];
uint8_t ptype = mc_get_payload_type(header);  // bits [5:2]
// Найти first_payload_byte после header + transport_codes + path

switch (ptype) {
case MC_TYPE_TXT_MSG:
case MC_TYPE_REQ:
case MC_TYPE_RESPONSE:
case MC_TYPE_ANON_REQ:
    // Проверить first_payload_byte из ACL (FRAM)
    return lp_acl_check(first_payload_byte, full_pub_key);

case MC_TYPE_GRP_TXT:
case MC_TYPE_GRP_DATA:
    // Проверить channel_hashes[8]
    for (i = 0; i < num_channels; i++)
        if (first_payload_byte == channel_hashes[i]) return true;
    return false;

case MC_TYPE_ADVERT:
    // Проверить contact_type (bits [3:0]) ∈ {1..4}
    // lp_acl_exists(pub_key[0]) — уже известный → принять всегда
    // Иначе — фильтр по config_auto_add_mode
    // Для новых Chat-контактов:
    //   lp_acl_add_pending_ecdh(pub_key[0], &raw[idx])
    //   — LP сохраняет pub_key локально И зеркалирует в shared memory
    //     pending_ecdh[] для HP early-wakeup handler
    ...
case MC_TYPE_ACK:
case MC_TYPE_CONTROL:
case MC_TYPE_TRACE:
case MC_TYPE_PATH:
case MC_TYPE_MULTIPART:
    return true;  // всегда принимать

default:
    return false;
}
```

---

## 6. CR6. CRиптография на LP-core

LP-core использует компактные криптоалгоритмы:

| Алгоритм | Код | Константы | Назначение |
|----------|-----|-----------|------------|
| SHA256 | ~600 б | 256 б (K[64]) | Хэши, HMAC, ACK CRC, дедупликация |
| AES-128-ECB (decrypt) | ~800 б | 512 б (inv_sbox) | Дешифрование TXT_MSG и секретов FRAM |
| HMAC-SHA256 | ~200 б | — | Верификация MAC |

**Важно:** Полная реализация ECDH (Curve25519) НЕ нужна на LP-core — секреты предвычислены HP-core.

---

## 7. Генерация ACK на LP-core

Когда приходит TXT_MSG и HP-core спит (`hp_core_active == 0`):

1. Извлечь src_hash → поиск в таблице предвычисленных секретов (`MC_LP_MAX_CONTACTS = 32`)
2. HMAC-SHA256 верификация → AES-128-ECB дешифрация
3. Вычислить ACK CRC = `SHA256(dec_data || sender_pub_key)[0..3]`
4. Собрать ACK пакет с путём (path)
5. Отложить отправку (избежать конфликта с HP TX)
6. Отправить через `sx_start_tx()` при следующем таймерном тике

---

## 8. SX1262 Конфигурация (LoRa)

Параметры (из `mc_lora_config_t` в shared memory):

| Параметр | Значение |
|----------|----------|
| Частота | 906.875 МГц |
| Spreading Factor | SF11 |
| Bandwidth | 250 кГц |
| Coding Rate | 4/7 |
| Preamble | 16 символов |
| Sync Word | 0x12 |
| TX Power | +22 dBm |

Инициализация SX1262:
1. Reset → Standby
2. TCXO (DIO3, 1.8V)
3. Калибровка (RC, PLL, ADC)
4. DC-DC регулятор
5. LoRa модуляция
6. Частота, PA config, TX params
7. Modulation params (SF, BW, CR)
8. Packet params (preamble, CRC)
9. Sync word = 0x12
10. DIO mapping (RxDone, TxDone on DIO1)
11. IQ polarity fix (errata 15.4)
12. Непрерывный RX (`SX_SET_RX` с 0xFFFFFF timeout)

---

## 9. Таймер и Idle Poll

LP_TIMER работает в one-shot режиме:

- **Idle Poll**: `CONFIG_MESHOK_LP_IDLE_POLL_MS = 2500 мс` — проверка SX1262 (защита от зависания). SPI-опрос реально происходит раз в 10 тиков (2.5 сек).
- **TX Watchdog**: короткий период при активном TX
- **Button Debounce**: короткий период после нажатия кнопки

Влияние на энергопотребление: < 1 мкА дополнительно (SX1262 RX потребляет 4.2-5.5 мА постоянно).

---

## 10. GPИспользование памяти LP-core

| Секция | Размер | Описание |
|--------|--------|----------|
| `.text` (код) | ~10-12 KB | Все модули LP-core + криптография |
| `.data` | ~20 B | Инициализированные переменные |
| `.bss` (shared + таблицы) | ~15 KB | meshcore_shared_t + ACL индекс + буферы |
| **Итого** | ~27 KB | Из ~30 KB зарезервированных LP RAM |
| **Свободно** | ~3 KB | Запас |

Конфигурация: `CONFIG_ULP_COPROC_RESERVE_MEM=30000`

---

## 11. AXP202 и RTC Mailboxes

### AXP202 (PMIC)
LP-ядро периодически опрашивает AXP202 и кэширует телеметрию:
- `axp202_battery_mv` — напряжение батареи
- `axp202_charge_ma` — ток зарядки
- `axp202_discharge_ma` — ток разрядки
- `axp202_charging` — статус зарядки
- `axp202_power_source` — источник питания

HP-core может отправить команду через `axp202_command` (чтение/запись регистра).

### DS3231N RTC
- Чтение/запись времени через mailbox
- 1Hz SQW обновляет `lp_timestamp` (UNIX timestamp)
- `lp_tz_offset` — смещение часового пояса

---

## 12. Связанные документы

- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура проекта
- [SHARED_MEMORY.md](SHARED_MEMORY.md) — карта shared memory
- [FRAM.md](FRAM.md) — FRAM и ACL система
- [PINOUT.md](PINOUT.md) — конфигурация GPIO
