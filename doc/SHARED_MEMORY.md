# Shared Memory — Карта разделяемой памяти LP ↔ HP

**Дата обновления:** 2026-12-31 (сверено компилятором после увеличения `MC_MAX_CHANNELS` 8→40: `sizeof = 6240` при `MESHOK_LP_SHARED_DIAG=y` и `6160` при `=n`; смещения полей после `channel_hashes` сдвинуты на +32)
**Источник:** `main/meshcore_shared.h`
**Структура:** `meshcore_shared_t` (`__attribute__((aligned(4)))`, фактическое выравнивание компилятора `align=8` из-за `uint64_t`)
**Расположение:** LP RAM, доступна обоим ядрам

---

## 0. Подключение из HP-core (C++)

Символ `ulp_meshcore_shared` экспортируется из ELF-файла LP-прошивки через
linker-скрипт ULP. В HP-коде он объявлен как **безразмерный массив байтов**
(стандартный embedded-паттерн для linker-символов, представляющих адрес
начала области памяти неизвестного размера, а не реальный объект):

```cpp
extern "C" uint8_t ulp_meshcore_shared[];

meshcore_shared_t *shared =
    reinterpret_cast<meshcore_shared_t *>(&ulp_meshcore_shared);
```

Прямое объявление как `uint32_t ulp_meshcore_shared` приводило бы к
`-Werror=array-bounds` при доступе к полям структуры через cast, т.к.
компилятор видит объект размером только 4 байта.

---

## 1. Общая сводка

| Параметр | Значение |
|----------|----------|
| `MC_MSG_BUFFER_SIZE` | 2048 (кольцевой буфер 2 КБ) |
| `MC_DUMP_BUFFER_SIZE` | 2048 (dump-буфер 2 КБ) |
| Выделено LP RAM (`CONFIG_ULP_COPROC_RESERVE_MEM`) | 30912 байт (увеличено со `30000` после выявленного переполнения стека LP, R14) |
| `sizeof(meshcore_shared_t)` | **6240 байт** при `MESHOK_LP_SHARED_DIAG=y` (default, `align=8`) или **6160 байт** при `=n`. Все рабочие поля стоят до диагностического хвоста и имеют **одинаковые смещения при любом `MESHOK_LP_SHARED_DIAG`** |
| Использовано LP-core (.text+.rodata+.data+.bss до стека) | ~27500 байт |
| Ёмкость стека LP (`__stack_top` − конец `.bss`) | **2076 Б** в штатном релизе 2026-12-31 (`DIAG=y`, `LP_UART_DBG_CMD=y`, `LP_UART_DBG_CURRENT=y`, `TEST_INJ=n`; до `MC_MAX_CHANNELS=40` было 2108 Б; порог `MESHOK_LP_MIN_STACK_BYTES=1536`) |

> **Правило владения командой (этап 5):** запись поля `command` (и параметров командных mailbox LP) на стороне HP выполняется **только** в модуле `main/meshcore/mc_lp_gateway.c` под единым командным mutex gateway (`mc_lp_gw_lock`). Проверяется `tools/check_lp_gateway_boundaries.sh`. Поле `command` сбрасывает в `LP_CMD_NONE` только LP при завершении команды (`status == ERR_LP_OK` или `ERR_LP_ABORTED`); HP при таймауте тикета `command` не перезаписывает (сброс зависшей команды допускается только в `mc_lp_gw_watchdog_reset_cmd` перед штатным перезапуском LP watchdog'ом).

---

## 1A. Точная карта смещений полей (автогенерирована компилятором 2026-12-29, волна 2)

Таблица для конфигурации по умолчанию `MESHOK_LP_SHARED_DIAG=y` (`STACK_PAINT=n`, `sizeof = 6240`), пересчитана компилятором 2026-12-31. Поля, помеченные `[DIAG]`, входят в единый хвостовой блок `#if CONFIG_MESHOK_LP_SHARED_DIAG` — при `MESHOK_LP_SHARED_DIAG=n` они отсутствуют, а **смещения всех остальных (рабочих) полей остаются ровно такими же** (`sizeof = 6160`). При `MESHOK_LP_STACK_PAINT=y` в самый хвост (после `s6_diag` или `ipc_version`) дописывается `lp_bor_count` (`uint32_t`, смещение 6236 при `DIAG=y` и 6160 при `DIAG=n`). Каждое смещение проверяется `MC_STATIC_ASSERT` в `meshcore_shared.h` для всех 4 комбинаций флагов.

| Поле | Смещение (`offsetof`) | Размер (`sizeof` поля) |
|------|----------------------|-----------------------|
| `identity_hash` | 0 | 1 |
| `self_pub_key` | 1 | 32 |
| `self_pub_key_valid` | 33 | 1 |
| `channel_hashes` | 34 | 40 |
| `num_channels` | 74 | 1 |
| `config_default_hash_size` | 75 | 1 |
| `config_auto_add_mode` | 76 | 1 |
| `hp_core_active` | 77 | 1 |
| `lora_config` | 78 | 11 |
| `config_scope_key` | 89 | 16 |
| `lp_initialized` | 105 | 1 |
| `wakeup_reason` | 106 | 1 |
| `rx_packet_count` | 108 | 2 |
| `filtered_count` | 110 | 2 |
| `sx1262_error` | 112 | 1 |
| `sleep_button_pending` | 113 | 1 |
| `command` | 114 | 1 |
| `tx_len` | 115 | 1 |
| `tx_result` | 116 | 1 |
| `lp_acl_result` | 117 | 1 |
| `tx_packet` | 118 | 255 |
| `promisc_mode` | 373 | 1 |
| `lp_acl_initialized` | 374 | 1 |
| `lp_acl_index` | 376 | 512 |
| `lp_acl_cmd_slot` | 888 | 2 |
| `lp_acl_cmd_data` | 890 | 65 |
| `lp_dedup_table` | 955 | 512 |
| `lp_dedup_idx` | 1467 | 1 |
| `axp202_ready` | 1468 | 1 |
| `axp202_command` | 1469 | 1 |
| `axp202_result` | 1470 | 1 |
| `axp202_reg` | 1471 | 1 |
| `axp202_value` | 1472 | 1 |
| `axp202_error` | 1473 | 1 |
| `axp202_seq` | 1474 | 1 |
| `axp202_power_source` | 1475 | 1 |
| `axp202_charging` | 1476 | 1 |
| `axp202_battery_mv` | 1478 | 2 |
| `axp202_charge_ma` | 1480 | 2 |
| `axp202_discharge_ma` | 1482 | 2 |
| `rtc_ready` | 1484 | 1 |
| `rtc_command` | 1485 | 1 |
| `rtc_result` | 1486 | 1 |
| `rtc_error` | 1487 | 1 |
| `rtc_year` | 1488 | 2 |
| `rtc_month` | 1490 | 1 |
| `rtc_day` | 1491 | 1 |
| `rtc_hour` | 1492 | 1 |
| `rtc_minute` | 1493 | 1 |
| `rtc_second` | 1494 | 1 |
| `lp_timestamp` | 1496 | 8 |
| `fram_msg_initialized` | 1504 | 1 |
| `fram_msg_count` | 1506 | 2 |
| `fram_msg_total_stored` | 1508 | 4 |
| `fram_pending_drain` | 1512 | 1 |
| `dump_state` | 1513 | 1 |
| `dump_msg_count` | 1514 | 2 |
| `dump_data_len` | 1516 | 2 |
| `pending_ecdh_count` | 1518 | 1 |
| `pending_ecdh` | 1519 | 512 |
| `buf_head` | 2032 | 2 |
| `buf_tail` | 2034 | 2 |
| `buffer` | 2036 | 2048 |
| `dump_buffer` | 4084 | 2048 |
| `rx_commit_bytes` | 6132 | 2 |
| `rx_diag_flags` | 6134 | 2 |
| `lp_session_nonce` | 6136 | 4 |
| `lp_tx_step` | 6140 | 1 |
| `lp_loop_count` | 6144 | 4 |
| `lp_crash_cause` | 6148 | 4 |
| `lp_crash_pc` | 6152 | 4 |
| `ring_full_drops` | 6156 | 2 |
| `ipc_version` | 6158 | 2 |
| `rx_crc_errors` `[DIAG]` | 6160 | 2 |
| `rx_dropped` `[DIAG]` | 6162 | 2 |
| `max_drain_count` `[DIAG]` | 6164 | 4 |
| `lp_last_irq` `[DIAG]` | 6168 | 2 |
| `lp_main_state` `[DIAG]` | 6170 | 1 |
| `lp_fram_ok` `[DIAG]` | 6171 | 1 |
| `lp_fram_id` `[DIAG]` | 6172 | 4 |
| `lp_ack_sent` `[DIAG]` | 6176 | 2 |
| `lp_ack_fail` `[DIAG]` | 6178 | 2 |
| `axp202_irq_status` `[DIAG]` | 6180 | 5 |
| `axp202_irq_count` `[DIAG]` | 6185 | 1 |
| `s6_diag` `[DIAG]` | 6188 | 48 |
## 2. Список полей meshcore_shared_t

### 2.1 Configuration (HP пишет, LP читает)

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `identity_hash` | uint8_t | 1 | SHA256(pub_key)[0] — наш хэш для фильтрации |
| `channel_hashes[40]` | uint8_t[40] | 40 | Хэши подписанных каналов (`MC_MAX_CHANNELS=40`) |
| `num_channels` | uint8_t | 1 | Кол-во активных каналов (0–40) |
| `config_default_hash_size` | uint8_t | 1 | 1, 2 или 3 (из Settings) |
| `config_auto_add_mode` | uint8_t | 1 | Режим автодобавления контактов из ADVERT (MC_AUTO_ADD_*). LP-core использует его в `filter_packet()` для фильтрации по типу контакта; HP-core вытесняет старые контакты при переполнении списка. См. [CONTACT_MANAGEMENT.md](CONTACT_MANAGEMENT.md) |
| `hp_core_active` | uint8_t | 1 | 1 = HP активен, 0 = спит |
| `lora_config` | mc_lora_config_t | 11 (packed) | Параметры LoRa (частота, SF, BW, CR, preamble, sync, power) |

**mc_lora_config_t:**
```c
typedef struct __attribute__((packed)) {
    uint32_t frequency_hz;      // напр. 906875000
    uint8_t  spreading_factor;  // 7-12
    uint8_t  bandwidth;         // 0=125, 1=250, 2=500 кГц
    uint8_t  coding_rate;       // 1=4/5, 2=4/6, 3=4/7, 4=4/8
    uint16_t preamble_length;   // символы (default 16)
    uint8_t  sync_word;         // LoRa sync word (default 0x12)
    int8_t   tx_power;          // dBm (default 22)
} mc_lora_config_t;  // 11 bytes (packed)
```

### 2.2 Status (LP пишет, HP читает)

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `lp_initialized` | volatile uint8_t | 1 | SX1262 успешно инициализирован |
| `wakeup_reason` | volatile uint8_t | 1 | WAKEUP_REASON_* |
| `rx_packet_count` | volatile uint16_t | 2 | Всего принятых пакетов |
| `filtered_count` | volatile uint16_t | 2 | Прошедших фильтр |
| `sx1262_error` | volatile uint8_t | 1 | Код ошибки SX1262 |
| `sleep_button_pending` | volatile uint8_t | 1 | Кнопка SLEEP нажата |

### 2.3 TX Command (HP → LP)

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `command` | volatile uint8_t | 1 | LP_CMD_* |
| `tx_len` | volatile uint8_t | 1 | Длина TX пакета |
| `tx_result` | volatile uint8_t | 1 | TX_RESULT_* |
| `lp_acl_result` | volatile uint8_t | 1 | LP_ACL_RESULT_* |
| `tx_packet[255]` | uint8_t[255] | 255 | Данные пакета |

### 2.4 Рабочий флаг фильтра и диагностический блок `MESHOK_LP_SHARED_DIAG`

`promisc_mode` (`offset 341`, 1 Б) — **рабочая настройка**: переключатель `Promiscuous RX (debug)` в настройках приложения, LP ветвится по нему в `filter_packet()`. Не является удаляемой диагностикой.

Остальные поля бывшего раздела 2.4 находятся в хвостовом блоке `CONFIG_MESHOK_LP_SHARED_DIAG` (или удалены во второй волне, см. раздел в конце файла). Поля `lp_main_state` и `lp_fram_ok`/`lp_fram_id` относятся только к диагностике/логу.

| Поле | Тип | Размер | Статус и описание |
|------|-----|--------|-------------------|
| `promisc_mode` | volatile uint8_t | 1 | Всегда в структуре: принимать ВСЕ пакеты (фича фильтра) |
| `lp_main_state` | volatile uint8_t | 1 | `[DIAG]` Состояние цикла LP для лога/snapshot зависания |
| `lp_fram_ok` | volatile uint8_t | 1 | `[DIAG]` Результат `fram_init` (только стартовый лог HP; LP сам использует `fram_msg_initialized`) |
| `lp_fram_id[4]` | volatile uint8_t[4] | 4 | `[DIAG]` Device ID FRAM для стартового лога |

Удалённые во второй волне поля из старого раздела 2.4: `lp_sx_mode` и `lp_wakeup_count` (LP их никогда не писал — HP читал вечный 0), а также писавшиеся LP без единого читателя `lp_dio1_count`, `lp_irq_ever`, `lp_io_wakeups`, `lp_status_raw`, `lp_spi_timeouts`, `lp_spi_errors`. Поле `lp_bor_count` перенесено под `#if CONFIG_MESHOK_LP_STACK_PAINT` в самый хвост структуры.

Поля `rx_crc_errors` (2 Б), `rx_dropped` (2 Б), `max_drain_count` (4 Б), `lp_last_irq` (2 Б) также помечены `[DIAG]` и лежат в хвостовом диагностическом блоке.

### 2.6 ACL System (FRAM-based)

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `lp_acl_initialized` | volatile uint8_t | 1 | Индекс построен |
| `lp_acl_index[256]` | volatile uint16_t[256] | 512 | Prefix → Slot mapping |
| `lp_acl_cmd_slot` | volatile uint16_t | 2 | Целевой слот для команды |
| `lp_acl_cmd_data[65]` | uint8_t[65] | 65 | [pub_key:32][enc_secret:32][flags:1] |

### 2.7 TX Fallback Diagnostics

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|

### 2.8 TX Pre-flight Radio Params

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|

### 2.9 Deduplication

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `lp_dedup_table[64][8]` | uint8_t | 512 | SHA256(type\|\|payload)[0..7] |
| `lp_dedup_idx` | uint8_t | 1 | Текущий индекс (circular) |

### 2.10 ACK Statistics

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `lp_ack_sent` | volatile uint16_t | 2 | `[DIAG]` Успешно отправлено ACK LP (читается в `mc_diag` и `RX status` лог; при `DIAG=n` в `mc_status_view_t` = 0) |
| `lp_ack_fail` | volatile uint16_t | 2 | `[DIAG]` Ошибки расшифровки/отправки ACK LP (только логи) |

### 2.11 Reject Debug (удалён)

Поля `lp_reject_type`, `lp_reject_hash`, `lp_reject_num_ch`, `lp_reject_ch0` и счётчик `lp_dedup_hits` удалены во второй волне (2026-12-29): аудит показал, что LP их пишет, но их не читает ни один код HP, UI или FTDI. Рабочая таблица `lp_dedup_table[64][8]` и индекс `lp_dedup_idx` остаются без изменений.

### 2.12 AXP202 Mailbox

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `axp202_ready` | volatile uint8_t | 1 | AXP202 инициализирован |
| `axp202_command` | volatile uint8_t | 1 | AXP202_CMD_* |
| `axp202_result` | volatile uint8_t | 1 | AXP202_RESULT_* |
| `axp202_reg` | volatile uint8_t | 1 | Регистр |
| `axp202_value` | volatile uint8_t | 1 | Значение |
| `axp202_error` | volatile uint8_t | 1 | Код ошибки |
| `axp202_seq` | volatile uint8_t | 1 | Счётчик refresh |
| `axp202_power_source` | volatile uint8_t | 1 | Источник питания |
| `axp202_charging` | volatile uint8_t | 1 | Зарядка активна |
| `axp202_battery_mv` | volatile uint16_t | 2 | Напряжение батареи (мВ) |
| `axp202_charge_ma` | volatile uint16_t | 2 | Ток зарядки (мА) |
| `axp202_discharge_ma` | volatile uint16_t | 2 | Ток разрядки (мА) |
| `axp202_irq_status[5]` | volatile uint8_t[5] | 5 | `[DIAG]` IRQ Status registers 0x48-0x4C (только лог `AXP202 Power Event!` на HP) |
| `axp202_irq_count` | volatile uint8_t | 1 | `[DIAG]` Счётчик новых IRQ данных для того лога (сами 5 регистров LP читает и очищает всегда — нужно для кнопки PEK) |

### 2.13 DS3231M RTC Mailbox

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `rtc_ready` | volatile uint8_t | 1 | RTC инициализирован |
| `rtc_command` | volatile uint8_t | 1 | RTC_CMD_* |
| `rtc_result` | volatile uint8_t | 1 | RTC_RESULT_* |
| `rtc_error` | volatile uint8_t | 1 | Код ошибки |
| `rtc_year` | volatile uint16_t | 2 | Год (напр. 2026) |
| `rtc_month` | volatile uint8_t | 1 | Месяц (1-12) |
| `rtc_day` | volatile uint8_t | 1 | День (1-31) |
| `rtc_hour` | volatile uint8_t | 1 | Час (0-23) |
| `rtc_minute` | volatile uint8_t | 1 | Минуты (0-59) |
| `rtc_second` | volatile uint8_t | 1 | Секунды (0-59) |
| `lp_timestamp` | volatile uint64_t | 8 | UNIX timestamp (UTC), 1Hz SQW |

### 2.14 FRAM Message Buffer Metadata

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `fram_msg_initialized` | volatile uint8_t | 1 | FRAM header валиден |
| `fram_msg_count` | volatile uint16_t | 2 | Сообщений во FRAM |
| `fram_msg_total_stored` | volatile uint32_t | 4 | Всего записано во FRAM |
| `fram_pending_drain` | volatile uint8_t | 1 | Есть сообщения для drain |
| `dump_state` | volatile uint8_t | 1 | Состояние dump-буфера (IDLE/READY/CONSUMED) |

### 2.14a Pending ECDH Mirror (LP → HP, раннее пробуждение)

Зеркало LP-структуры `s_pending_ecdh[16]` — заполняется LP-core при приёме
**нового** Chat ADVERT (`lp_acl_add_pending_ecdh()`), читается HP-core в
обработчике `handle_new_contact_wakeup()` **до** инициализации периферии.

| Поле | Тип | Размер | Описание |
|------|-----|--------|----------|
| `pending_ecdh_count` | volatile uint8_t | 1 | Кол-во записей в зеркале (0..16) |
| `pending_ecdh[i].pub_key[32]` | uint8_t[32] | 32 | Полный Ed25519 публичный ключ для ECDH (префикс ACL = `pub_key[0]`) |

Поля `src_hash` и `timestamp` в **общем** зеркале удалены во второй волне: единственный вызов LP передаёт `src_hash == pub_key[0]`, а HP (`process_pending_ecdh_batch`) брал только `pub_key` (префикс вычисляет как `pub_key[0]`) и никогда не читал `timestamp`. Запись сжата с 40 Б до **32 Б** (`sizeof == 32`), весь массив — с 640 до **512 Б**. Локальный массив LP `s_pending_ecdh` не менялся.

**Жизненный цикл:**

1. LP-core принимает новый Chat ADVERT → `lp_acl_add_pending_ecdh(src_hash, pub_key32)`
   пишет и в локальный `s_pending_ecdh[]` (со `src_hash` и `timestamp`),
   и в зеркало `pending_ecdh[cnt].pub_key[32]`, инкрементирует `pending_ecdh_count`.
2. LP-core выставляет `wakeup_reason = WAKEUP_REASON_NEW_CONTACT` и будит HP.
3. HP-core в `handle_new_contact_wakeup()` (до SPIFFS/SD/LVGL) обходит
   `pending_ecdh[0..count-1]`, для каждой записи:
   - проверяет дубликат через `lp_acl_index[src_hash] != 0xFFFF` (пропуск);
   - вычисляет `ed25519_key_exchange()` → `secret[32]`;
   - шифрует `mc_aes128_encrypt(MC_MASTER_KEY, enc_secret, secret)`;
   - выбирает свободный слот (линейный поиск `lp_acl_index[s] == 0xFFFF`);
   - отправляет `LP_CMD_ACL_WRITE` через `meshcore_manager_acl_write()`;
   - LP-core записывает во FRAM и триггерит pending ACK (`lp_acl_trigger_pending_acks()`).
4. С этапа 6 ранний ECDH в `main.cpp` (`process_pending_ecdh_batch`) вызывается
   через `mc_lp_gateway` с общим аллокатором слотов и **не** сбрасывает `wakeup_reason`
   и **не** уходит сразу в сон: HP переходит в стадию C-headless, дочитывает
   оставшиеся `pending_ecdh`, выполняет полный P3-дренаж FRAM+RAM и `FLUSH_BARRIER`,
   затем `mc_sleep_coordinate_deep_sleep()` выставляет `LP_CMD_DUMP_DONE` через gateway,
   переводит `hp_core_active=0` в фазовом порядке с RISC-V fence и вызывает
   `esp_deep_sleep_start()` (или переходит в UI, если нажата кнопка SLEEP).

**Дубликат-защита (двухуровневая):**

- **HP-сторона**: проверка `lp_acl_index[prefix] != 0xFFFF` перед ECDH
  (защищает от повторного вычисления для контакта, уже записанного в ACL
  на предыдущем wakeup).
- **LP-сторона**: в обработчике `LP_CMD_ACL_WRITE` добавлена проверка
  `lp_acl_exists(new_prefix)` — если префикс уже во FRAM, LP сразу возвращает
  `LP_ACL_RESULT_OK` без SPI-записи.

**Размер зеркала:** `pending_ecdh_count` (1 Б) + 16 × 32 = **513 Б** данных (`offsetof(pending_ecdh) = 1487`, следующий `buf_head` = 2000).

### Хвост структуры и очистка отладочных полей (этап 6, `sizeof(meshcore_shared_t) == 6376`)

> **Примечание:** разделы ниже до конца этапа 7 описывают исторические этапы (6376/6384 Б). Актуальные размеры, смещения и правила `MESHOK_LP_SHARED_DIAG` — в разделе 1A и в конечном разделе «Вторая волна аудита» этого файла.

В этапе 6 выполнена проверка реального использования полей общей памяти по исходникам (`main/`, `components/`, `tests/`, `tools/`) и проверена полной сборкой всех компонентов. Удалены **19 неиспользуемых/write-only полей и 13 явных `_pad*`-полей** (выравнивание выполняет компилятор):

- Полностью не использовались нигде: `lp_sx_errors`, `lp_timer_wakeups`, `lp_tx_polls`, `rtc_initialized`, `lp_rtc_writes`, `lp_rtc_sync_count` (последние два — LP инкрементировал их, но ни один читатель их не читал).
- Писались LP, но никем не читались: `lp_diag_tx_freq_reg`, `lp_diag_tx_sf`, `lp_diag_tx_bw`, `lp_diag_tx_cr`, `lp_diag_tx_pwr`, `lp_diag_tx_sync`, `lp_diag_fallback_tx`, `lp_diag_fallback_mode`, `axp202_bat_dir` (удалено вместе с лишним чтением регистра `0x00` по I2C), `fram_msg_write_ptr_hi`.
- Записывалось HP, но не читалось ни LP, ни HP: `lp_tz_offset` (LP работает в UTC; `mc_lp_gw_set_tz_offset` оставлена совместимой пустой функцией).
- Читались только в verbose-логе, но LP их не заполнял: `lp_busy_level`, `lp_sync_msb` (убраны из формата и аргументов verbose-лога).

**Что проверено и оставлено:** поля снимка AXP202 `axp202_charge_ma`, `axp202_discharge_ma`, `axp202_charging`, `axp202_power_source`, `axp202_seq`, `axp202_error` первоначально попали под кандидаты, но при полной сборке компилятор показал, что их читает **`Settings` (`components/apps/setting/Setting.cpp`)** — они полностью сохранены вместе с их обновлением на LP, чтобы приложение `Settings` работало без деградации. Поля `axp202_battery_mv`, `axp202_result`, `axp202_value`, `axp202_reg`, `axp202_command`, `axp202_ready` используются mailbox gateway (`mc_lp_gw_axp202_request`) и тоже неизменны. Рабочие структуры (ACL, кольца, `lp_dedup_table`, `pending_ecdh`, `lp_reject_*`, `lp_last_irq`, `lp_sx_mode`, `lp_wakeup_count` для публичного клиента) сохранены.

Смещения всех полей пересчитаны компилятором и заданы `_Static_assert` на **каждое** поле структуры и на `sizeof` (автогенерация в два прохода с проверочной компиляцией хостовым gcc). Итоговый **`sizeof(meshcore_shared_t) = 6376` — ровно как до этапа 6**, хотя в хвост добавлено `volatile uint32_t s6_diag[12]` (48 Б). Ключевые поля IPC/сна сохранили прежние смещения: `command` = 82, `hp_core_active` = 45, `wakeup_reason` = 74, `sleep_button_pending` = 81. Новые точные смещения полей после удалённого диагностического блока (например `fram_msg_count` = 1562, `buf_head` = 2216, `lp_session_nonce` = 6324, `s6_diag` = 6328) взяты в таблице 1A выше. HP и LP компилируются из одного заголовка, `tools/check_lp_memory.py` проверяет совпадение адреса символа `meshcore_shared` (LP ELF) и `ulp_meshcore_shared` (HP ELF) и размера (`sizeof = 6376`).

`s6_diag[12]` пишет только HP, читает LP только для ответа на FTDI UART debug код `4` и сохраняется в LP RAM и через deep sleep HP, и через `ulp_lp_core_run` рестарт CPU LP. Индексы `S6D_*`: 0 `hp_boots`, 1 `user_ui_starts`, 2 `headless_starts`, 3 `headless_sleep_ret`, 4 `backlight_calls`, 5 `display_power_calls`, 6 `lp_recoveries`, 7 `last_headless_flags`, 8 `wd_snap_cmd` (также тестовый mailbox FTDI кодов 7/8), 9 `wd_snap_state_step`, 10 `wd_snap_crash`, 11 `p4_fail_total`.

Фазовое владение флагами сна: пока `hp_core_active == 1` `wakeup_reason` пишет только HP (через gateway с `fence rw,rw`), а LP пишет только `sleep_button_pending`; после записи `hp_core_active = 0` (после разрешения ULP wakeup) HP больше не пишет `wakeup_reason`/`sleep_button_pending` и не посылает LP команды.

## 3. Константы протокола MeshCore

### Payload Types
```
MC_TYPE_REQ          0x00
MC_TYPE_RESPONSE     0x01
MC_TYPE_TXT_MSG      0x02
MC_TYPE_ACK          0x03
MC_TYPE_ADVERT       0x04
MC_TYPE_GRP_TXT      0x05
MC_TYPE_GRP_DATA     0x06
MC_TYPE_ANON_REQ     0x07
MC_TYPE_PATH         0x08
MC_TYPE_TRACE        0x09
MC_TYPE_MULTIPART    0x0A
MC_TYPE_CONTROL      0x0B
MC_TYPE_RAW_CUSTOM   0x0F
```

### Route Types
```
MC_ROUTE_TRANSPORT_FLOOD    0x00
MC_ROUTE_FLOOD              0x01
MC_ROUTE_DIRECT             0x02
MC_ROUTE_TRANSPORT_DIRECT   0x03
```

### Wakeup Reasons
```
WAKEUP_REASON_NONE          0x00
WAKEUP_REASON_BUFFER_FULL   0x01
WAKEUP_REASON_SLEEP_BUTTON  0x02
WAKEUP_REASON_NEW_CONTACT   0x03
```

### LP Commands
```
LP_CMD_NONE             0x00
LP_CMD_TX_PACKET        0x01
LP_CMD_RECONFIG         0x02
LP_CMD_DUMP_REQ         0x03   // Legacy-вход: маршрутизируется на неразрушающий RX_PEEK
LP_CMD_ACL_WRITE        0x04   // Записать контакт в ACL
LP_CMD_ACL_DELETE       0x05   // Удалить контакт из ACL
LP_CMD_DUMP_DONE        0x06   // Завершить сессию перекачки / маркер сна HP (под s_lp_command_mutex)
LP_CMD_RX_PEEK          0x07   // Неразрушающее окно FRAM или RAM в dump_buffer (курсоры не двигаются)
LP_CMD_RX_COMMIT        0x08   // Коммит префикса rx_commit_bytes последнего окна (идемпотентно)
LP_CMD_RX_ABORT         0x09   // Закрыть окно без сдвига курсоров
LP_CMD_MC_TEST          0x0A   // Только CONFIG_MESHOK_MC_TEST_FAULTS=y (в релизе отсутствует)
```

### Contact Types
```
MC_CONTACT_CHAT       1
MC_CONTACT_REPEATER   2
MC_CONTACT_ROOM       3
MC_CONTACT_SENSOR     4
```

### Auto-add Modes
```
MC_AUTO_ADD_NONE       0
MC_AUTO_ADD_ALL        1
MC_AUTO_ADD_REPEATERS  2
MC_AUTO_ADD_CHAT       3
```

### Sizing
```
MC_MSG_BUFFER_SIZE      2048   // Ring buffer (2 KB)
MC_DUMP_BUFFER_SIZE     2048   // Dump buffer (2 KB)
MC_MAX_CHANNELS            40
MC_LP_MAX_CONTACTS        32   // Pre-computed secrets for ACK
MC_LP_DEDUP_SIZE          64   // Dedup entries
MC_ACL_MAX_CONTACTS      512   // FRAM ACL slots
MC_ACL_RECORD_SIZE        65   // 32 pub + 32 enc_secret + 1 flags
MC_ACL_FRAM_BASE     0x001000  // FRAM ACL start
MC_ACL_CACHE_SIZE          3   // MRU cache in SRAM
MC_ACL_PENDING_ECDH_SIZE  16   // Mirror size (LP→HP) for early-wakeup ECDH
MC_FRAM_MSG_BASE     0x009200  // FRAM message buffer start
MC_FRAM_HDR_SIZE          32
MC_FRAM_DATA_BASE    0x009220  // FRAM data start
MC_FRAM_DATA_SIZE     224736   // ~220 KB for messages
STORE_MAX_ENTRY        265   // MC_BUF_ENTRY_HDR_SIZE(10) + MC_MAX_TRANS_UNIT(255)
/* MC_FRAM_WAKE_THRESHOLD removed — HP woken only when RAM+FRAM both full */
```

---

## 4. Вспомогательные функции (inline)

```c
// Парсинг заголовка
uint8_t mc_get_payload_type(uint8_t header);   // bits [5:2]
uint8_t mc_get_route_type(uint8_t header);     // bits [1:0]
bool    mc_has_transport_codes(uint8_t header);

// Ring buffer
uint16_t mc_buf_free(const meshcore_shared_t *s);
void     mc_buf_write(meshcore_shared_t *s, const uint8_t *data, uint16_t len);
void     mc_buf_read(meshcore_shared_t *s, uint8_t *data, uint16_t len);
void     mc_buf_peek(const meshcore_shared_t *s, uint8_t *data, uint16_t offset, uint16_t len);

// Path encoding (MeshCore v1.11+)
uint8_t mc_path_get_hash_size(uint8_t path_len);
uint8_t mc_path_get_hash_count(uint8_t path_len);
uint8_t mc_path_get_byte_len(uint8_t path_len);
uint8_t mc_path_encode(uint8_t hash_size, uint8_t hash_count);
bool    mc_path_is_valid(uint8_t path_len);
uint8_t mc_path_empty(void);

// CRC16 для FRAM header
uint16_t fram_hdr_crc16(const uint8_t *data, uint32_t len);
```

---

## 5. Связанные документы

- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура
- [LP_CORE.md](LP_CORE.md) — прошивка LP-core
- [FRAM.md](FRAM.md) — FRAM и ACL

### Этап 7 — историческая запись до волны 2 (`ring_full_drops`, `ipc_version`, `buf_msg_count`)

- В конец `meshcore_shared_t` дописаны ровно два поля `uint16_t`: `ring_full_drops` (offset **6376**, размер 2) и `ipc_version` (offset **6378**, размер 2). Из-за `align=8` структуры итоговый `sizeof` = **6384 Б** (было 6376). Все старые `_Static_assert(offsetof(...))` остаются неизменными и проверяются компилятором на HP и LP.
- `ring_full_drops` пишет **только LP** (`lp_note_ring_full_drop()` в единственной ветке физического дропа `store_packet`, когда пакет не вместился ни в RAM, ни сбросом во FRAM): начинается с 0 на холодной загрузке LP, переживает deep sleep HP, насыщается на `UINT16_MAX`. `ipc_version` пишет **только HP** (`MC_IPC_VERSION = 1`) при холодной `load_binary`/`set_default_config`, при восстановлении по `lp_session_nonce` mismatch и после `ulp_lp_core_run` в watchdog recovery.
- Поле `buf_msg_count` (offset 2220, layout сохранён) больше **не инкрементируется и не декрементируется на LP** — хранит 0. Решения о пустоте RAM на HP (`retention_allowed_now`, drain, сон) берут `buf_head != buf_tail` / `mc_buf_free()`; UI статуса показывает точное `fram_msg_count` вместо счётчика RAM.


---

## Вторая волна аудита `meshcore_shared_t` и `MESHOK_LP_SHARED_DIAG` (2026-12-29)

Выполнена по задаче «Шаг 6» плана реструктуризации (решение пользователя: полный вариант очистки + Kconfig `default y`).

1. **Безусловно удалены мёртвые / write-only поля** (записи/чтения в коде удалены вместе с ними):
   - `lp_sx_mode` и `lp_wakeup_count` — LP никогда не писал их, HP/UI/логи читали всегда 0. Из публичного `mc_status_view_t` они не убраны (ABI сохранён, `svc_get_status` оставляет их 0 через `memset`); из текстовой статусной строки `MeshCoreApp` выведены мёртвые `SX mode` и `wake`.
   - Писавшиеся LP без единого читателя: `lp_dio1_count`, `lp_irq_ever`, `lp_io_wakeups`, `lp_status_raw`, `lp_spi_timeouts`, `lp_spi_errors`, `lp_dedup_hits`, `lp_reject_type/hash/num_ch/ch0`.
   - Мёртвый слот `buf_msg_count` (после этапа 7 всегда 0; чтение его значения на HP уже не использовалось — `mc_client_service` выставляет `out->buf_msg_count = 0` явно). Правило `check_lp_gateway_boundaries.sh` (запрет слова `buf_msg_count` в `mc_core_service`) продолжает работать.
2. **`lp_bor_count`** перенесён в конец структуры под `#if CONFIG_MESHOK_LP_STACK_PAINT` (`default n`) — это mailbox `bss_end` для закраски стека, а не BOR-счётчик.
3. **`pending_ecdh` ужат с 640 до 512 Б**: каждая запись теперь только `uint8_t pub_key[32]` (32 Б вместо 40 Б с паддингом).
4. **Kconfig `CONFIG_MESHOK_LP_SHARED_DIAG`** (`default y`): в единый хвостовой блок после `ipc_version` вынесены `rx_crc_errors`, `rx_dropped`, `max_drain_count`, `lp_last_irq`, `lp_main_state`, `lp_fram_ok`, `lp_fram_id`, `lp_ack_sent`, `lp_ack_fail`, `axp202_irq_status[5]`, `axp202_irq_count` и `s6_diag[12]`.
   - При `DIAG=y` (default) поведение полностью прежнее: FTDI-код `4` отдаёт 48 байт `s6_diag`, счётчики и логи работают. Формат кадров FTDI кодов `2` и `4` и `mc_status_view_t` неизменны.
   - При `DIAG=n` поля и их LP-обновления исключаются из прошивки, FTDI-код `4` не обслуживается (падает на общий 2-байтный `send_ack2` без тела `s6_diag`; `lp_debug_button_press_mode(4)` — no-op), HP-записи `s6_diag[...]` отключены, `mc_status_view_t` возвращает 0 для скрытых счётчиков. Логи `RX status`/`MC-DIAG`/`LP STALL`/TX_END печатают усечённый набор или 0.
   - Тестовые опции `MESHOK_LP_UART_DBG_TEST_INJ`, `MESHOK_MC_STAGE6_AUTOTEST`, `MESHOK_MC_STAGE6_LP_FAULT_TEST`, `MESHOK_MC_STAGE6_GATE_HOOKS` делают `select MESHOK_LP_SHARED_DIAG` — проверено на сборке: принудительный `DIAG=n` при `TEST_INJ=y` автоматически переключается в `DIAG=y`, так что тестовый mailbox `s6_diag[8]` всегда доступен.
5. **Функциональные поля, которые важно не путать с диагностикой (оставлены вне `DIAG`):**
   - `lp_tx_step` — занятость радио в gateway (`mc_lp_poll` TX-ветки), `radio_busy` и детектор LP stall 20 с.
   - `lp_loop_count` — проверка `loops_moved` воркером восстановления LP после `ulp_lp_core_run`.
   - `rx_diag_flags` — протокольный результат окна (биты `COMMIT_REJECT`/`COMMIT_IO_FAIL`/`COMMIT_POS_MISMATCH` дают `MC_LP_TICKET_FAIL` в gateway).
   - `fram_msg_total_stored` — проверка тихого окна P3 перед полным дренажем.
   - `lp_crash_cause`/`lp_crash_pc` (по 4 Б) — причина и PC паники LP, доступные HP без FTDI.
   - `rx_packet_count` (идёт в FTDI-статус код 2 во сне HP, лог resume) и `filtered_count` (используется самим LP как детектор сохранения пакета в `store_packet` + UI/логи).
6. **`MC_IPC_VERSION` поднят с 1 до 2**: смещения части рабочих полей изменились относительно этапа 7; при пробуждении HP из сна проверка `s_shared->ipc_version != MC_IPC_VERSION` (`meshcore_manager.c`) отловит старое содержимое LP RAM и перезагрузит LP-бинарник с согласованным layout. Смещения всех рабочих полей (`identity_hash`..`ipc_version`, включая `command`=82, `hp_core_active`=45, `wakeup_reason`=74, `sleep_button_pending`=81) теперь **одинаковы при обоих значениях `MESHOK_LP_SHARED_DIAG`**.
7. **Замеры LP ELF (`tools/check_lp_memory.py`, `ULP_COPROC_RESERVE_MEM=30912` неизменен):**
   - `DIAG=y` (релиз): `sizeof(meshcore_shared_t)=6208`, `meshcore_shared` = `0x5010d360` (совпадает LP/HP), LP `.text` = 19700 Б, **ёмкость стека LP = 2556 Б** (было 2212 Б — прирост +344 Б за счёт уменьшения структуры, внутренних паддингов и пересчёта размещения `.bss`).
   - `DIAG=n`: `sizeof=6128`, **ёмкость стека LP = 2908 Б**.
8. **Проверки:** host `ctest` 13/13 PASS, все три boundary-скрипта — 0 нарушений, сборка ESP-IDF v6.0.1 с `DIAG=y` и `DIAG=n` без новых предупреждений, проверка 4 комбинаций `DIAG`×`STACK_PAINT` на `_Static_assert`. Прошито на плате `MeshOK` (релиз `DIAG=y`): по FTDI пройден цикл сон (`0`) → приём от `LarsonTest` DM на `MeshOK` и сообщения в `#furtest` во время deep sleep HP (`rx_packet_count` 3→8, +103 байта пакетов в RAM-кольце LP) → сервисный wake `BUFFER_FULL` (`3`) → headless-обслуживание со сливом на SD и самостоятельным возвратом в сон (`headless_starts=1`, `headless_sleep_ret=1`, `last_headless_flags=7`, `fram_msg_count=0`, `buf_head==buf_tail`) → пробуждение кнопкой (`1`) в UI. `lp_recoveries=0`, `p4_fail_total=0`, `s6_diag` сохранился в LP RAM между deep sleep HP (счётчик `hp_boots` вырос ровно на число штатных пробуждений HP из deep sleep: 1→3).
