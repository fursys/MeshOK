# Message Flow — Поток сообщений и IPC

**Дата обновления:** 2026-06-05
**Источники:** `main/lp_core/lp_core_meshcore.c`, `main/meshcore_manager.c`, `main/meshcore_shared.h`, `main/main.cpp`

---

## 1. Физическая основа — разделяемая память

Вся коммуникация между ядрами построена на структуре `meshcore_shared_t`, размещённой в LP RAM. Эта память видима обоим ядрам:

1. **LP-core:** напрямую обращается к глобальной переменной `meshcore_shared`
2. **HP-core:** через указатель `s_shared = (meshcore_shared_t *)&ulp_meshcore_shared`

Структура содержит:
- Конфигурацию (LoRa-параметры, хэши, флаги) — HP пишет, LP читает
- **RAM-буфер** (`buffer[2048]`, 2 КБ) + `buf_head`/`buf_tail` — кольцевой буфер приёма LoRa
- **Dump-буфер** (`dump_buffer[2048]`, 2 КБ) — буфер перекачки LP→HP для записи на SD
- **FRAM-буфер** (224 КБ внешней FRAM) — расширенный буфер для deep sleep
- TX-команду (`command`, `tx_packet[]`, `tx_result`) — HP пишет команду, LP выполняет
- Mailboxes для AXP202 и DS3231M RTC
- Статистику/диагностику — LP пишет, HP читает
- Флаги состояния: `hp_core_active`, `wakeup_reason`, `sleep_button_pending`

---

## 2. Архитектура событий LP-core

LP-core работает по модели **event-driven WFI loop**:

```
                    LP-core main loop
                    ==================

    while (1) {
        disable interrupts (mstatus.MIE)
        if (queue_empty) wfi  ← спит до прерывания
        enable interrupts (mstatus.MIE)

        1. Обработка 1Hz SQW (RTC tick)
        2. Извлечение HIGH-priority событий (DIO1 → LoRa)
        3. Извлечение NORMAL-priority событий (SW cmd, AXP)
    }

    Источники пробуждения:
      LP_IO  → DIO1 (LoRa RX/TX done)     [HIGH priority]
      LP_IO  → 1Hz SQW от DS3231          [main loop tick]
      LP_IO  → AXP202 IRQ (PEK press)     [NORMAL priority]
      PMU/SW → HP→LP command              [NORMAL priority]
```

### Очередь событий (двухуровневая, lock-free)

| Уровень | Слоты | События |
|---------|-------|---------|
| HIGH | 8 | `LP_EVENT_RADIO_DIO1` |
| NORMAL | 16 | `LP_EVENT_SW_CMD`, `LP_EVENT_POWER_IRQ`, `LP_EVENT_TIMER`, `LP_EVENT_BUTTON` |

Безопасный WFI реализован через отключение `mstatus.MIE` перед проверкой очереди и WFI.

LP_TIMER отключён. Все периодические задачи выполняются по 1Hz SQW от DS3231.

---

## 3. Путь входящего пакета (LoRa → RAM/FRAM → SD)

### 3.1. Приём на LP-core

```
SX1262 DIO1 posedge
    ↓
ulp_lp_core_lp_io_intr_handler()
    → lp_queue_push(LP_PRIO_HIGH, LP_EVENT_RADIO_DIO1, status)
    → s_lora_req = 1 (флаг приоритета SPI)
    ↓
main loop: process_sx1262_irq()
    → sx_get_irq_status()
    → sx_read_packet() → pkt_buf[], snr
    → rx_packet_count++
```

### 3.2. Фильтрация

`filter_packet()` разбирает заголовок MeshCore:

| Тип пакета | Критерий приёма |
|------------|----------------|
| `TXT_MSG`, `REQ`, `RESPONSE`, `PATH`, `ANON_REQ` | payload[0] найден в ACL (FRAM) либо в pending-ECDH |
| `GRP_TXT`, `GRP_DATA` | payload[0] совпадает с одним из `channel_hashes[]` |
| `ADVERT` | Валидация типа контакта + проверка ACL/pending-ECDH |
| `ACK`, `CONTROL`, `TRACE`, `MULTIPART` | Всегда принимаются |

### 3.3. Дедупликация

`lp_seen_packet()` — SHA256(type || payload)[0..7], таблица 64×8 байт.

### 3.4. Сохранение в буфер

`store_packet()` — двухуровневая буферизация с массовым сбросом RAM→FRAM:

```
Пакет прошёл фильтр и дедупликацию → store_packet(raw, len, snr)
    ↓
RAM ring buffer вмещает запись (mc_buf_free >= 10 + len)?
    ├── НЕТ → flush_ram_to_fram() (при -2 s_lora_req — 1 повтор) → проверка места снова
    │         └── места всё ещё нет → физический дроп: ring_full_drops++ (насыщение)
    │                                   + BUFFER_FULL wake при !hp_core_active, return
    └── Место есть → mc_buf_write() (заголовок 10 Б + пакет в RAM), filtered_count++
                     → если RAM почти полон (< STORE_MAX_ENTRY): post-write flush_ram_to_fram()
                     → мягкий порог при !hp_core_active: свободный FRAM < LP_WAKE_FREE_FRAM_BYTES (8 КБ)
                       ИЛИ RAM почти полон → lp_request_wakeup_reason(BUFFER_FULL) + ULP wake
                       (пакет УЖЕ сохранён в RAM/FRAM — при пересечении порога пакет не теряется).
              │         Текущий пакет → свежий RAM.
              │
              └── НЕТ → буди HP (BUFFER_FULL) и дропай пакет
```

**`flush_ram_to_fram()`** — массовый сброс:
1. Вычисляет `ram_used` в RAM-кольце
2. Проверяет место во FRAM (`mc_fram_avail_bytes(hdr.used_bytes)`)
3. Копирует префикс записей из RAM во FRAM по записям с bounded retry и cooperative сбросом `s_lora_req`
4. Один раз записывает и коммитит обновлённый заголовок v2 FRAM (`write_ptr`, `read_ptr` не меняется, `used_bytes`, `msg_count`, CRC16)
5. Только после успешного коммита заголовка двигает `buf_tail` на закоммиченные байты (RAM-окно HP `RX_PEEK` при этом защищено от сброса); при ошибке RAM не очищается

**Формат записи (RAM и FRAM одинаковый):**

```
[mc_buf_entry_hdr_t: 10 байт] [raw_packet: N байт]
  len(1) + snr(1) + timestamp(8)     ↑ raw LoRa packet
```

### 3.5. ACK-генерация (автономная, без HP)

LP-core отправляет ACK для TXT_MSG когда HP спит, используя предвычисленные ECDH-секреты из FRAM-based ACL.

---

## 4. Путь HP → LP: команды и передача

### 4.1. Механизм сигнализации

HP-core использует PMU/SW interrupt для немедленного пробуждения LP-core. **С этапа 5 запись `command` выполняется только внутри `mc_lp_gateway.c` под единым mutex gateway** (`mc_lp_*_start` / `mc_lp_poll` — неблокирующие тикеты для `mc_core_task`, bounded `*_sync` для legacy/платформенных потоков). Прямая запись `command` вне gateway проверяется скриптом `tools/check_lp_gateway_boundaries.sh`.

Единый путь (без флага `MESHOK_MC_CORE_V2` с этапа 8; `drain_task`/`mc_defer` удалены) использует задачу `mc_core_task` (`mc_core_service.c`): окна `RX_PEEK` → store batch на `storage_task` → `RX_COMMIT`/`RX_ABORT` выполняются через тикеты gateway, исходящие TX — неблокирующими TX-тикетами с автоматом `PENDING → SENT → DELIVERED` (входящие ACK распознаются и в `MC_TYPE_ACK`/`MULTIPART`, и в зашифрованном `PATH_RETURN` с inner ACK — см. `doc/ACK_DEFERRED.md` и `main/meshcore/mc_core_service.c`). Предикаты дренажа и тихого окна P3 считаются по `fram_msg_count`/`fram_pending_drain` и `buf_head != buf_tail`, без `buf_msg_count`.

```c
// Только внутри mc_lp_gateway.c (под mutex gateway):
s_shared->command = LP_CMD_TX_PACKET;
ulp_lp_core_sw_intr_trigger();
```

LP-core просыпается из WFI за несколько мкс и обрабатывает команду.

### 4.2. Протокол отправки пакета (HP → LP)

```
meshcore_send_packet(data, len)
    ├─ 1. Ждёт завершения предыдущей команды (до 1 с)
    ├─ 2. Копирует пакет в tx_packet[]
    ├─ 3. tx_len = len, tx_result = PENDING
    ├─ 4. command = LP_CMD_TX_PACKET + SW interrupt
    │   [LP: sx_start_tx() → command = NONE]
    ├─ 5. HP ждёт tx_result != PENDING (до 10 с)
    │   [DIO1 TX_DONE → tx_result = SUCCESS]
    └─ 6. HP читает tx_result
```

---

## 5. Путь LP → HP: пробуждение и перекачка через dump-буфер

### 5.1. Причины пробуждения HP

| Причина | Когда |
|---------|-------|
| `WAKEUP_REASON_BUFFER_FULL (0x01)` | RAM и FRAM не вмещают максимальный пакет (265 Б) |
| `WAKEUP_REASON_SLEEP_BUTTON (0x02)` | Нажата кнопка PEK при спящем HP |
| `WAKEUP_REASON_NEW_CONTACT (0x03)` | TXT_MSG от нового контакта (нужен ECDH) |

### 5.2. Архитектура перекачки — dump-буфер

Перекачка сообщений с LP-core на HP-core (для записи на SD) использует **единый dump-буфер** в shared memory:

```
┌──────────────┐         ┌──────────────┐         ┌──────────┐
│  FRAM 224KB  │────────►│  Dump buffer │────────►│  SD Card │
│              │  LP чит │    2 KB      │  HP чит │          │
│  (overflow)  │  LP пис │  (shared mem)│  HP пис │          │
└──────────────┘         └──────────────┘         └──────────┘
                               ▲
┌──────────────┐               │
│  RAM ring    │───────────────┘
│  buffer 2KB  │  LP чит (если FRAM пуст)
│              │
└──────────────┘
```

**Ключевые принципы:**
- **Единый pipeline**: и FRAM, и RAM отдаются через один dump-буфер
- **LP-core** читает данные (из FRAM или RAM) и кладёт в dump-буфер
- **HP-core** забирает из dump-буфера и пишет на SD
- **Ping-pong синхронизация** через `dump_state` без мьютексов
- **LP-core продолжает штатную работу**: LoRa → RAM → FRAM при переполнении

**Размеры буферов:**

| Буфер | Размер | Расположение |
|-------|--------|-------------|
| RAM ring buffer | 2048 Б (2 КБ) | LP RAM (meshcore_shared.buffer[]) |
| Dump buffer | 2048 Б (2 КБ) | LP RAM (meshcore_shared.dump_buffer[]) |
| FRAM data area | ~224 КБ | Внешняя FRAM (MB85RS2MT) |

Dump-буфер вмещает ~7 сообщений за один раунд (при среднем размере ~265 Б на максимальное сообщение, ~140 Б на типичное).

### 5.3. Протокол перекачки (этап 1, транзакционный `RX_PEEK` / `RX_COMMIT`)

```
                    HP-core (mc_core_service / sleep coordinator)       LP-core
                    ==================================        =======

 1. s_drain_mutex (bounded wait, один дренаж за раз)
    Быстрая проверка: RAM пуст (buf_tail==buf_head) и FRAM пуст?
    ├── Да → return 0 (без лишнего пробуждения LP)
    └── Нет ↓

 2. Свободный batch_window слот из пула 4 в PSRAM (до RX_PEEK)
    s_lp_command_mutex (bounded)
    command = LP_CMD_RX_PEEK, SW interrupt ─────────────────►
    ждёт command == LP_CMD_NONE (bounded LP_CMD_TIMEOUT_MS)

                                                          rx_peek_window():
                                                            - если s_pending_peek.valid: то же окно
                                                            - иначе читает FRAM (если msg_count>0)
                                                              иначе RAM снимок [buf_tail..buf_head]
                                                              в dump_buffer БЕЗ сдвига курсоров
                                                            s_pending_peek.valid = 1
                                                            dump_state = DUMP_STATE_READY
                                                          command = LP_CMD_NONE

 3. Копирует окно в batch_window слот (вне s_lp_command_mutex не удерживает),
    dump_state = DUMP_STATE_CONSUMED; отпускает s_lp_command_mutex
    Пустое окно + FRAM и RAM пусты → тихое окно 400 мс без новых данных → выход

 4. Отправляет дескриптор {slot_index, generation} (0x8000|idx, gen)
    в s_storage_queue и ждёт done_sem слота bounded
    (MESHOK_STORE_BATCH_TIMEOUT_MS) — s_lp_command_mutex НЕ держится

                    storage_task (единственный писатель файлов истории):
                    MC_STORAGE_CMD_PROCESS_RAW_BATCH:
                      для каждой записи окна: разбор → файл append проверенный
                      → счётчики total_msgs/unread_count только ПОСЛЕ записи файла
                      (OK), либо SKIP (дубль/не наш/не расшифровался/лог), либо
                      RETRY_STORAGE (обрыв префикса до этого элемента)
                    1 раз atomic save dirty метаданных → результат commit_bytes

 5. По результату:
    ├── commit_bytes > 0 → s_lp_command_mutex:
    │   rx_commit_bytes = cb; command = LP_CMD_RX_COMMIT ───►
    │                                                     двигает ровно 1 курсор
    │                                                     на cb после проверки
    │                                                     границы записи;
    │                                                     повтор при закрытом окне
    │                                                     = идемпотентный no-op
    │   serr (была RETRY на хвосте)? Продолжаем с нового курсора
    │   (остаток перечитается PEEK; сбой на 1-м элементе даст cb==0 ниже)
    └── commit_bytes == 0 или таймаут store → LP_CMD_RX_ABORT (курсоры не двигаются)
        → bounded P4 backoff (MESHOK_STORE_ERR_*); после MAX_RETRIES подряд
          сессия завершается, незакоммиченные данные остаются во FRAM/RAM

 Нет max_rounds и нет общего лимита времени сессии: цикл идёт, пока очередь не пуста
 (с тихим окном). RX_ABORT безопасен: он никогда не двигает указатели чтения.
### 5.4. Dump-буфер: формат данных

Dump-буфер содержит последовательность записей — тех же `mc_buf_entry_hdr_t + raw_packet`, что в RAM и FRAM:

```
dump_buffer[0..dump_data_len]:
  [entry_hdr:10][raw_1:N₁][entry_hdr:10][raw_2:N₂]...[entry_hdr:10][raw_k:Nₖ]
```

HP-core парсит последовательно:
```c
pos = 0;
while (pos + HDR_SIZE <= data_len) {
    memcpy(&hdr, &dump_buffer[pos], HDR_SIZE);
    pos += HDR_SIZE;
    raw = &dump_buffer[pos];
    process_raw_packet(raw, hdr.len, hdr.snr, recv_ts);
    pos += hdr.len;
}
```

### 5.5. Синхронизация окна `dump_state` и `s_lp_command_mutex`

```
DUMP_STATE_IDLE (0)     — окно закрыто / не открыто
DUMP_STATE_READY (1)    — LP заполнил dump_buffer для открытого окна s_pending_peek
DUMP_STATE_CONSUMED (2) — HP скопировал окно в свой batch-слот (на курсоры не влияет)
```

**Гарантии:**
- На стороне HP доступ к `command`, `dump_buffer`/`dump_state`/`rx_commit_bytes`/`rx_diag_flags` для команд дренажа осуществляется под `s_lp_command_mutex`; сам дренаж-сессия целиком сериализована `s_drain_mutex`.
- LP владеет внутренним состоянием открытого окна `s_pending_peek`: повторный `RX_PEEK` при открытом окне возвращает то же самое окно и не трогает `dump_buffer` новыми данными. `RX_ABORT` и идемпотентный `RX_COMMIT` его закрывают.
- `buf_tail` (RAM) и `read_ptr`/`used_bytes`/`msg_count` (FRAM) HP напрямую не пишет — их сдвигает только `RX_COMMIT` после проверки границы записи.

### 5.6. Безопасность RAM-кольца без отключения прерываний надолго

- Чтение RAM окна в `rx_peek_window()` копирует снимок записей `mc_ram_peek_window` из `[buf_tail, buf_head)` без изменения `buf_tail` и без деструктивного чтения. Новые пакеты LP дописываются на `buf_head` и попадут в следующее окно.
- Открытое RAM-окно защищено от сброса `flush_ram_to_fram` (функция возвращает 0 и откладывает сброс, пока `s_pending_peek` открыто по RAM-источнику). Благодаря этому незакоммиченные пакеты физически не перезаписываются вытеснением в FRAM.
- Продвижение `buf_tail` (для RAM) и `read_ptr`/`used_bytes`/`msg_count` (для FRAM) выполняет только `RX_COMMIT` после подтверждения записи store; поле `buf_msg_count` удалено из структуры во второй волне очистки (2026-12-29).

### 5.7. FIFO-порядок

Порядок сообщений гарантирован однородностью окна:
1. Сначала отдаются окна из **FRAM** (`mc_fram_peek_window_into` от текущего `read_ptr` — старые записи).
2. Только когда FRAM очередь пуста (`msg_count == 0`), `RX_PEEK` отдаёт окна из **RAM** от `buf_tail` до `buf_head`.
3. При ошибке записи `RETRY_STORAGE` коммитится только непрерывный префикс `0..commit_bytes`, остаток окна перечитывается с обновлённого курсора — порядок обработки сохраняется, вечного залипания на пакете, не предназначенном для хранения (`GRP_DATA`/`ACK`/битый decrypt), нет благодаря классификации `MC_INGEST_SKIP`.

### 5.8. Работа LoRa во время перекачки

LP-core продолжает штатную работу:
- LoRa пакеты принимаются через DIO1 → `store_packet()` → RAM ring buffer
- При переполнении RAM → стандартный `flush_ram_to_fram()` → FRAM
- Во время Phase 2 (~1 мс) прерывания отключены — пакет буферизуется в SX1262 FIFO
- Новые сообщения, поступившие во время перекачки, обрабатываются в следующем dump-раунде

### 5.9. Оптимизация пустых вызовов

`meshcore_drain_buffer()` начинается с быстрой проверки:

```c
if (buf_head == buf_tail &&
    (!fram_msg_initialized || !fram_pending_drain)) {
    return 0;  // ничего нет — пропускаем
}
```

Это избегает обращения к LP-core и shared memory когда сообщений нет (большую часть времени при работе в реальном времени).

---

## 5a. Раннее пробуждение для ECDH (`WAKEUP_REASON_NEW_CONTACT`)

### 5a.1. Проблема

Полный старт UI с SD/store занимает десятки секунд. ACK-таймаут отправителя короче.

### 5a.2. Решение этапа 6

Ранний вход `process_pending_ecdh_batch(true)` в `main.cpp` выполняется до `meshcore_storage_init()` и до SPIFFS/SD/UI (только NVS уже инициализирован). Ключи и ECDH работают через `mc_lp_gateway` и единый аллокатор ACL слотов. В отличие от старого кода HP больше **не** уходит в сон сразу после ECDH без перекачки буферов: после быстрого прохода ECDH (для ~100 мс ACK turnaround) HP переходит в стадию C-headless, которая по уровню дочитывает оставшиеся `pending_ecdh` (неудачные ключи сохраняются в `pending_ecdh`) и выполняет полный P3-дренаж FRAM+RAM с барьером записи перед сном.

### 5a.3. Алгоритм

1. Проверка `lp_acl_initialized` и загрузка ключа Ed25519 из NVS (`meshcore_storage_load_identity_only`).
2. Публикация `self_pub_key` через `mc_lp_gw_set_self_identity` (`hp_core_active` уже установлен в 1 фазовой функцией gateway после снятия boot-снимка).
3. Снимок `pending_ecdh[0..count-1]` → для каждого ключа (если префикс ещё не в `lp_acl_index`): общий аллокатор слота (`mc_lp_gw_acl_alloc_slot_for_pub`) → ECDH → AES encrypt → `mc_lp_gw_acl_write_sync` → LP пишет ключ во FRAM и триггерит отложенный ACK.
4. Компактация зеркала `pending_ecdh` выполняется только если за время обработки LP не дописал новых записей в хвост; иначе записи остаются до следующего прохода (дубликаты подавляются `lp_acl_index` и guard `lp_acl_exists` в LP).
5. Переход в C-headless: обработка остатка `pending_ecdh` и FRAM+RAM по уровню до пустых курсоров и тихого окна P3 → общий путь сна шага 6. На headless-пути экран/подсветка не включаются никогда (контролируется счётчиками `s6_diag` и проверяется физически).

---

## 6. Цикл Deep Sleep и автономный headless (этап 6)

### Засыпание (HP → LP): единый координатор `mc_sleep_coordinate_deep_sleep()`

Вызывается из `sleep_manager.c` (кнопка или auto-sleep по `lv_timer` idle timeout) и из `run_headless_service_until_sleep_or_user()`. `enter_deep_sleep()`, `meshcore_prepare_sleep()` — тонкие обёртки над координатором. Задачи сном не приостанавливаются (`vTaskSuspend`/`vTaskResume` в коде сна/core/store отсутствуют).

```
1. QUIESCING: mc_core_service_begin_quiesce(auto)
   - режим QUIESCING_SLEEP (MEV_SLEEP_BEGIN), новые клиентские команды -> BUSY_QUIESCING,
     новые ADVERT не стартуют, retention запрещён; подсветка гасится только если UI был активен.
2. TX quiesce (при active HP):
   - auto-sleep отменяется сразу при активной/несданной пользовательской TX (UI остаётся бодрствовать).
   - кнопка SLEEP ждёт непрерывного радио-TX до MESHOK_SLEEP_TX_QUIESCE_TIMEOUT_MS (12 с);
     оставшиеся QUEUED -> FAILED(REBOOT_OR_SLEEP) через mc_tx_item_abort_for_sleep и store UPDATE_STATUS.
3. Ожидание LP command == LP_CMD_NONE через gateway (mc_lp_gw_wait_command_idle).
4. Полный P3-дренаж FRAM+RAM через mc_core_service_drain_full_sync(1000) срезами по 1 с БЕЗ общего
   таймера сессии и лимита окон (коммитятся только OK/SKIP, курсоры двигает только LP).
   Повторное нажатие кнопки на любом шаге quiesce/drain/handoff ОТМЕНЯЕТ сон (восстановление UI/SD).
   При исправной SD выход только по пустым fram_msg_count=0, !fram_pending_drain, buf_tail==buf_head
   и тихому окну 400 мс. При P4 RETRY_STORAGE после bounded повторов — допускается уход с остатком
   в LP ring (read_ptr/buf_tail остаются на первом незаписанном элементе).
5. LP_CMD_DUMP_DONE через mc_lp_gateway (ожидание command == LP_CMD_NONE) — пока hp_core_active==1.
6. FLUSH_BARRIER на storage_task (bounded MESHOK_SLEEP_FLUSH_BARRIER_TIMEOUT_MS=15 с, sticky latch),
   затем UNMOUNT_SD строго на storage_task через meshcore_storage_unmount_sd() (до 3 попыток P4).
   Питание SD (ESP_LDO_VO4, НЕ AXP202): unmount всегда сбрасывает пины GPIO39–44 в floating без
   подтяжек и sleep-переопределений; отключение VO4 через sd_pwr_ctrl_del_on_chip_ldo выполняется при
   CONFIG_MESHOK_SD_LDO_VO4_OFF_IN_SLEEP=y (при ошибке unmount VO4 не отключается).
7. Фазовый handoff флагов (RISC-V fence rw,rw в mc_lp_gateway):
   - проверка sleep_button_pending при hp_core_active==1 (1 -> отмена сна, remount SD, ACTIVE_USER);
   - при hp_core_active==1 записать wakeup_reason = NONE + fence;
   - esp_sleep_enable_ulp_wakeup() (и timer wakeup при P4 backoff) ДО hp_core_active=0;
   - hp_core_active = 0 + fence. После этого HP не пишет wakeup_reason/sleep_button_pending и не шлёт LP команды;
   - контрольное чтение: если sleep_button_pending==1 или wakeup_reason==SLEEP_BUTTON — вернуть hp_core_active=1+fence,
     сбросить флаги, повторно смонтировать SD через store и остаться бодрствовать в ACTIVE_USER;
   - иначе поля НЕ трогать (свежая сервисная причина BUFFER_FULL/NEW_CONTACT сохраняется — ULP wakeup уже
     разрешён, поэтому HP проснётся и обслужит её), bsp_display_power_off (только если был UI), кормёжка TWDT
     и esp_deep_sleep_start().
```

### Пробуждение (LP → HP): стадии `app_main`

```
app_main:
  Стадия A: NVS, TZ из NVS -> boot-снимок {esp_cause, wakeup_reason, sleep_button_pending, lp_session_nonce, уровни буферов}
            ДО записи флагов -> mc_lp_gw_hp_phase_set_active() (hp_core_active=1 + fence через gateway)
            -> при NEW_CONTACT ранний быстрый ECDH до монтирования SD -> meshcore_manager_init (на wake флаги не пишет).
  Стадия B: решение режима по снимку:
            пользовательская сессия: холодный старт ИЛИ причина SLEEP_BUTTON (wakeup_reason==2 или sleep_button_pending).
            сервисные причины BUFFER_FULL / NEW_CONTACT / другие ULP / timer пробуждения -> HEADLESS.
  C-headless: MOUNT_SD через storage_task (meshcore_storage_init), mc_core_service_start(true) -> HEADLESS_MAINT.
              БЕЗ SPIFFS, дисплея, подсветки, LVGL, Brookesia, SNTP, sleep_monitor и retention.
              Обслуживает pending_ecdh/ACL и уровень FRAM+RAM (два последовательных сервисных события могли
              перезаписать wakeup_reason — обработка идёт по уровню обоих условий, а не только по enum).
              Кнопка SLEEP во время headless -> доводит текущую партию store и без перезагрузки HP переводит
              сервис в ACTIVE_USER и поднимает UI стадией C-user в этом же HP-сеансе (LP RAM не перезагружается).
              Иначе после P3 (или P4 backoff лестницы 30/60/120/300/600/900 с с потолком 15 мин при ошибках SD) ->
              mc_sleep_coordinate_deep_sleep(..., MC_SLEEP_FLAG_HEADLESS, ...) -> deep sleep.
  C-user:    SPIFFS, условный sync фильтров/ACL (только cold boot или потеря контекста LP `lp_cfg_reapply`),
             активный режим core service, дисплей/LVGL/Brookesia (`start_user_ui_session`, один раз на HP-сеанс),
             `Settings` (батарея/AXP/time/TZ через gateway mailbox).
```

---

## 7. Схема буферизации

```
┌──────────┐    ┌──────────────┐    ┌──────────────┐
│  SX1262  │    │  RAM ring    │    │  FRAM ring   │
│  LoRa RX │───►│  buffer      │───►│  buffer      │
│          │    │  2 KB        │    │  224 KB      │
└──────────┘    └──────────────┘    └──────────────┘
   LP-core         LP пишет          LP пишет
                   (store_packet)    (flush_ram_to_fram)

                        │                    │
                        ▼                    ▼
                 ┌──────────────────────────────┐
                 │      rx_peek_window()         │
                 │   окно FRAM (приоритет) либо  │
                 │   окно RAM — без сдвига курс. │
                 │   LP_CMD_RX_PEEK              │
                 └──────────────────────────────┘
                                │
                                ▼
                 ┌──────────────────────────────┐
                 │   dump_buffer[2048]           │
                 │   (shared memory, LP RAM)     │
                 │   s_pending_peek на LP        │
                 └──────────────────────────────┘
                                │
                                ▼
                 ┌──────────────────────────────┐
                 │ batch_window слот → s_storage_queue│
                 │   (PROCESS_RAW_BATCH, слоты 4, gen)│
                 └──────────────────────────────┘
                                │
                                ▼
                 ┌──────────────────────────────┐
                 │ storage_task (meshcore_storage) │
                 │ store_ingest_one → файл+счётч.  │
                 │ → commit_bytes префикса       │
                 └──────────────────────────────┘
                                │
                                ▼
                    LP_CMD_RX_COMMIT → LP продвигает
                    read_ptr / buf_tail на commit_bytes

---------|-----|------------|
| `LP_CMD_NONE` | 0x00 | Нет команды |
| `LP_CMD_TX_PACKET` | 0x01 | Передать пакет через LoRa |
| `LP_CMD_RECONFIG` | 0x02 | Перечитать lora_config |
| `LP_CMD_DUMP_REQ` | 0x03 | Legacy-алиас: вызывает неразрушающий `rx_peek_window()` (HP его в дренаж не шлёт) |
| `LP_CMD_ACL_WRITE` | 0x04 | Записать контакт во FRAM ACL |
| `LP_CMD_ACL_DELETE` | 0x05 | Удалить контакт из FRAM ACL |
| `LP_CMD_DUMP_DONE` | 0x06 | Маркер ухода HP в сон (только через `mc_lp_gw_drain_done_sync()` в `mc_lp_gateway.c`) |
| `LP_CMD_RX_PEEK` | 0x07 | Неразрушающий PEEK окна FRAM (если FRAM непуст) или RAM в `dump_buffer` |
| `LP_CMD_RX_COMMIT` | 0x08 | Коммит префикса `rx_commit_bytes` окна (граница записи проверяется; повтор идемпотентен) |
| `LP_CMD_RX_ABORT` | 0x09 | Закрыть открытое окно без сдвига курсоров |

---

## 9. Watchdog и отказоустойчивость

### HP-core watchdog для LP-core

В `mc_core_service` (старый `drain_task` удалён на этапе 8):
- Признак зависания — непрерывная занятость LP mailbox (`command != NONE` или `lp_tx_step != 0`) ≥ 20 с при `hp_core_active == 1` (отсутствие роста heartbeat/счётчиков во сне WFI зависанием НЕ считается).
- При восстановлении: снимок состояния в `s6_diag[8..10]`, сброс mailbox через `mc_lp_gw_watchdog_reset_cmd` и `ulp_lp_core_run()` (сохраняет LP RAM — `lora_config`, фильтры, курсоры ring, `nonce`), затем фоновый `lp_recovery_worker_task` проверяет ответ LP (`RX_ABORT`) и возвращает конфиг LoRa из NVS при расхождении.

### LP-core watchdog для SX1262

1. **Primary:** DIO1 interrupt
2. **Fallback:** проверка chip mode при активном TX

### SPI таймауты

`LP_SPI_TIMEOUT = 500000 ≈ 100 мс`

### Panic handler

LP-core сохраняет `mcause`/`mepc` в `lp_crash_cause`/`lp_crash_pc`.

---

## 10. Сводная таблица межъядерного взаимодействия

| Направление | Механизм | Триггер | Что происходит |
|-------------|----------|---------|----------------|
| HP → LP | `command` + SW interrupt | TX / reconfig / ACL | LP обрабатывает команду |
| LP → HP | `ulp_lp_core_wakeup_main_processor()` | Буфер полон / кнопка / контакт | HP пробуждается |
| HP → LP | `LP_CMD_RX_PEEK` + `s_lp_command_mutex` | drain session | LP неразрушающе заполняет `dump_buffer` |
| HP → LP | `LP_CMD_RX_COMMIT` / `LP_CMD_RX_ABORT` | после `storage_task` | Коммит записанного префикса либо закрытие окна без сдвига |
| HP → LP | `LP_CMD_DUMP_DONE` | Перекачка завершена / сон | Завершение сессии |
| HP ↔ LP | Mailbox (AXP202, RTC) | Чтение регистров / времени | HP пишет команду, LP выполняет |

### Шаблон mailbox для будущих мини-сервисов LP (контракт этапа 7, раздел 6.2 плана)

Сейчас пустые сервисы и резерв под их payload **не создаются**. Когда появится первый реальный сервис на LP, нужен отдельный mailbox (не смешивая с MeshCore `command`/`dump_*` и mailbox AXP202/RTC):

- заголовок `{service_id, opcode, request_seq, flags/status, len}` + inline-payload фиксированного малого размера в shared LP RAM (размер выделяется под конкретный сервис при его добавлении);
- на неизвестный `service_id`/`opcode` LP возвращает код ответа `UNSUPPORTED` (не сбрасывая и не занимая чужие команды);
- обработка в главном WFI-цикле LP состоит только из неблокирующих шагов с ограниченным временем на шаг (не задерживая приём LoRa/ACK и обработку кнопки);
- указатели на HP RAM запрещены — только оффсеты внутри выделенного mailbox в shared LP RAM;
- перед включением сервиса в релиз обязательна проверка `python3 tools/check_lp_memory.py` и контроль худшего стекового кадра (помним, что `.text` и `.bss` LP делят один резерв RAM со стеком).

---

---

## 11. Связанные документы

- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура
- [LP_CORE.md](LP_CORE.md) — прошивка LP-core
- [SHARED_MEMORY.md](SHARED_MEMORY.md) — карта shared memory
- [FRAM.md](FRAM.md) — FRAM и ACL система
- [PINOUT.md](PINOUT.md) — конфигурация GPIO
- [ACK_DEFERRED.md](ACK_DEFERRED.md) — отложенный ACK
