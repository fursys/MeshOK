# FRAM — FRAM-хранилище и ACL-система

**Дата обновления:** 2026-06-02
**Чип:** Fujitsu MB85RS2MT (256 КБ)
**Интерфейс:** LP SPI (GPIO2/3/4, CS=GPIO6)

---

## 1. Обзор

FRAM (Ferroelectric RAM) MB85RS2MT используется для энергонезависимого хранения контактов, ключей и буфера сообщений. LP-ядро является эксклюзивным владельцем шины SPI для работы с FRAM. HP-ядро **никогда** не обращается к FRAM напрямую — все операции записи/удаления выполняются через прокси-команды в shared memory.

---

## 2. Карта FRAM

| Адрес | Размер | Назначение |
|-------|--------|------------|
| 0x00000 – 0x00FFF | 4 KB | Системные данные (reserved) |
| 0x001000 – 0x08FFF | 32 KB | ACL: Access Control List (512 записей × 65 Б) |
| 0x009000 – 0x0091FF | 512 B | Зарезервировано |
| 0x009200 – 0x00921F | 32 B | FRAM Message Buffer Header (mc_fram_hdr_t) |
| 0x009220 – 0x3FFFF | ~220 KB | FRAM Message Buffer Data |

---

## 3. ACL (Access Control List)

### 3.1. Формат записи (65 байт)

```
Offset  Size  Field
------  ----  -----
  0      32   public_key[32]      — X25519 публичный ключ контакта
 32      32   enc_secret[32]      — ECDH shared secret, зашифрованный MC_MASTER_KEY (AES-128-ECB)
 64       1   flags               — Bit 7: is_active (1=валидная запись)
```

**MC_ACL_RECORD_SIZE = 65** (32 + 32 + 1)

### 3.2. Индекс в LP SRAM

LP-ядро поддерживает индекс `lp_acl_index[256]` в shared memory:
- **Тип:** массив `uint16_t[256]`
- **Логика:** `lp_acl_index[public_key[0]] = slot_number` (0xFFFF = пусто)
- **Персистентность:** сохраняется при Deep Sleep, перестраивается при Cold Boot

### 3.3. Алгоритм поиска

1. Извлечь `prefix = src_hash` из пакета (первый байт payload)
2. `slot = lp_acl_index[prefix]`
3. Если slot == 0xFFFF → контакт не найден → DROP
4. Прочитать запись из FRAM: `addr = MC_ACL_FRAM_BASE + slot * 65`
5. Сравнить полный public_key (обработка коллизий до 16 слотов)
6. Прочитать `enc_secret[32]`, расшифровать AES-128-ECB с MC_MASTER_KEY
7. Использовать shared_secret для HMAC verify + AES decrypt пакета

---

## 4. Pending Pipeline (обработка новых контактов)

Когда LP-core получает ADVERT от узла, которого нет в ACL:

### 4.1. Pending ECDH (16 записей)
```c
typedef struct {
    uint8_t  src_hash;     // Первый байт публичного ключа
    uint8_t  pub_key[32];  // Полный Ed25519 публичный ключ отправителя
                           // (зеркалируется в meshcore_shared.pending_ecdh[]
                           // для HP early-wakeup ECDH)
    uint32_t timestamp;    // Время получения ADVERT
} lp_pending_ecdh_t;       // MC_ACL_PENDING_ECDH_SIZE = 16
```

Локальный буфер `s_pending_ecdh[]` на LP-core содержит все три поля.
После приёма Chat ADVERT функция `lp_acl_add_pending_ecdh(src_hash, pub_key32)`
заполняет локальную запись и одновременно зеркалирует
`(src_hash, pub_key[32], lp_timestamp)` в `meshcore_shared.pending_ecdh[]`,
инкрементируя `pending_ecdh_count`. Зеркало читается HP-core в early-wakeup
handler `handle_new_contact_wakeup()` (см. [MESSAGE_FLOW.md](MESSAGE_FLOW.md) §5a)
до инициализации периферии, чтобы успеть отправить ACK в пределах таймаута.

### 4.2. Pending ACK (2 записи)
```c
typedef struct {
    uint8_t  packet[64];   // Копия пакета (достаточно для ACK)
    uint8_t  len;
    uint8_t  src_hash;
    bool     is_valid;
} lp_pending_ack_t;        // MC_ACL_PENDING_ACK_SIZE = 2
```

### 4.3. Workflow нового контакта
1. LP получает ADVERT → фильтрует по `config_auto_add_mode` (см. [CONTACT_MANAGEMENT.md](CONTACT_MANAGEMENT.md)):
   `ALL` — все типы, `CHAT`/`REPEATERS` — только совпадающий тип, `NONE` — отклоняет все
2. Для Chat-контактов: добавляет src_hash в `lp_pending_ecdh`
3. Будит HP-core (`WAKEUP_REASON_BUFFER_FULL` при заполнении буфера или по расписанию drain)
4. HP-core вычисляет ECDH, шифрует секрет → отправляет `LP_CMD_ACL_WRITE`
5. LP-core записывает во FRAM, обновляет индекс
6. LP-core проверяет `lp_pending_ack` → отправляет отложенные ACK

---

## 5. Шифрование

Все секреты хранятся в FRAM зашифрованными:
- **Алгоритм:** AES-128-ECB
- **Мастер-ключ:** `MC_MASTER_KEY` ("MeshOK_MasterKey") в `meshcore_crypto_shared.h`
- HP-core шифрует перед отправкой командой `LP_CMD_ACL_WRITE`
- LP-core расшифровывает "на лету" через `lp_aes128_ecb_decrypt()`

---

## 6. FRAM Message Buffer (кольцевой буфер во FRAM)

Логический кольцевой буфер во FRAM для хранения сообщений при переполнении RAM-буфера. Использует массовый сброс (flush) вместо поштучной записи.

### 6.1. Заголовок v2 (mc_fram_hdr_t, 32 байта, нативное 4-байтное выравнивание без `packed`)

```c
typedef struct {
    uint32_t magic;         // @0, 0x4D434652 ("MCFR")
    uint32_t write_ptr;     // @4, смещение 0..MC_FRAM_DATA_SIZE-1 от MC_FRAM_DATA_BASE
    uint32_t read_ptr;      // @8, смещение 0..MC_FRAM_DATA_SIZE-1
    uint32_t used_bytes;    // @12, занято байт в кольце 0..MC_FRAM_DATA_SIZE
    uint32_t total_stored;  // @16
    uint32_t total_drained; // @20
    uint16_t version;       // @24, MC_FRAM_HDR_VERSION = 2 (v1 = 1)
    uint16_t msg_count;     // @26, число записей в очереди FRAM
    uint16_t _reserved;     // @28, 0
    uint16_t checksum;      // @30, CRC16/CCITT первых 30 Б
} mc_fram_hdr_t;            // sizeof == 32 (MC_FRAM_HDR_SIZE), проверено _Static_assert
```

### 6.2. Константы

```
MC_FRAM_MSG_BASE       0x009200
MC_FRAM_HDR_SIZE       32
MC_FRAM_DATA_BASE      0x009220
MC_FRAM_DATA_SIZE      224736   // ~219.5 KB
MC_FRAM_MAGIC          0x4D434652
STORE_MAX_ENTRY        265      // MC_BUF_ENTRY_HDR_SIZE(10) + MC_MAX_TRANS_UNIT(255)
```

### 6.3. Операции с буфером (этап 1, LP1)

- **`flush_ram_to_fram()` / `mc_fram_flush_ram_prefix()`** — сброс RAM→FRAM по снимку `[tail..head]`:
  - Возвращает **`int32_t`**: `> 0` число закоммиченных сообщений, `0` нечего сбрасывать, `< 0` ошибка (`-2` исчерпаны bounded retry/`s_lora_req`, `-3` нет места или переполнение `msg_count`, `-1` сбой заголовка). Никакого `uint8_t` и превращения `-1` в `255`.
  - Проверяет место `valid_bytes <= MC_FRAM_DATA_SIZE - hdr.used_bytes` до записи; пишет записи с локального `wp` (с wrap по `MC_FRAM_DATA_SIZE`) с bounded retry (`CONFIG_MESHOK_LP_FRAM_RETRY_MAX`) и cooperative pump `s_lora_req` (без вызова тяжёлого `process_sx1262_irq` в глубоком стеке — DIO1-события остаются в high-очереди для главного цикла LP).
  - Заголовок FRAM записывается **один раз в конце** через bounded retry. Только после успешного коммита заголовка двигается `buf_tail` на закоммиченное число байт; при сбое RAM не очищается, старый `write_ptr` перезапишет незакоммиченный хвост при следующей попытке. Ложный `Post-write flush OK` исключён.
  - Пока открыто RAM-окно (`s_pending_peek.valid && source == RX_SRC_RAM`), сброс этого RAM префикса откладывается (возврат `0`), чтобы окно `RX_PEEK` оставалось консистентным.
  - **Мягкий порог раннего пробуждения и `ring_full_drops` (этап 7):** в `store_packet` после успешного сохранения пакета в RAM (и штатного post-write flush при `mc_buf_free < STORE_MAX_ENTRY`) проверяется условие `!hp_core_active && (s_cached_fram_avail < LP_WAKE_FREE_FRAM_BYTES (8192 Б) || mc_buf_free < STORE_MAX_ENTRY)` — HP будится по `BUFFER_FULL` заранее, но уже сохранённый пакет не теряется. Поле `ring_full_drops` (`uint16_t`, насыщение на `UINT16_MAX`, пишет только LP) инкрементируется **только** при фактическом дропе пакета (не влез ни в RAM после попытки flush, ни сбросом во FRAM — при транзиентном `-2` делается одна повторная попытка flush). Поле `buf_msg_count` на LP не считается.
  - Зеркала `fram_msg_count`/`fram_pending_drain` и кэш свободных байт FRAM `s_cached_fram_avail = mc_fram_avail_bytes(hdr.used_bytes)` синхронизируются в `sync_fram_mirrors()` только с закоммиченным заголовком (без чтения SPI FRAM на каждый пакет).
- **Миграция v1 → v2:** старый заголовок v1 разбирается по явным байтовым смещениям v1 (`version` u16 @4, `write_ptr` u16 @6, `read_ptr` u16 @8, `msg_count` u16 @10, `total_stored` u32 @12, `total_drained` u32 @16, `checksum` u16 @28, CRC по первым 28 Б). `msg_count` сохраняется, точный `used_bytes` измеряется обходом записей (`mc_fram_migrated_measure_used`); при пустой FRAM (`magic == 0` или `0xFFFFFFFF`) инициализируется чистый v2; при повреждённом заголовке взводится `MC_RX_DIAG_FRAM_HDR_CORRUPT` и сырой hex 32 Б передаётся HP в `dump_buffer` с явным логом на HP.
- **Транзакционное окно `RX_PEEK` / `RX_COMMIT` / `RX_ABORT` (команды `0x07`/`0x08`/`0x09`):**
  - `LP_CMD_RX_PEEK` (и legacy `LP_CMD_DUMP_REQ`, маршрутизируемый на тот же неразрушающий обработчик) копирует однородное окно из FRAM (если `msg_count > 0`) либо RAM в `dump_buffer[2048]` и выставляет `dump_state = DUMP_STATE_READY`, **не сдвигая курсоры**. Повторный `PEEK` без коммита возвращает то же самое открытое окно (`s_pending_peek`).
  - `LP_CMD_RX_COMMIT` проверяет, что `rx_commit_bytes` точно совпадает с границей записей окна (`mc_window_validate_commit_bytes`), и двигает только один курсор (`read_ptr`/`used_bytes`/`msg_count` во FRAM с учётом параллельно дописанного хвоста от актуального `cur`, либо `buf_tail` в RAM). При уже закрытом окне (`s_pending_peek.valid == 0`) повторный `RX_COMMIT` — **идемпотентный no-op** (двойного сдвига указателей нет).
  - `LP_CMD_RX_ABORT` закрывает окно (`s_pending_peek.valid = 0`, `dump_state = IDLE`) без сдвига курсоров.
  - HP выполняет сессию дренажа через `meshcore_drain_buffer()` по циклу `RX_PEEK → MC_STORAGE_CMD_PROCESS_RAW_BATCH (storage_task) → RX_COMMIT` под `s_drain_mutex` и `s_lp_command_mutex`: без `max_rounds` и без общего лимита времени сессии, с выходом по пустым FRAM+RAM и тихому окну (`MESHOK_DRAIN_QUIET_WINDOW_MS`, 400 мс) либо bounded P4 backoff при ошибках записи SD.

## 7. Proxy-Write (LP_CMD_ACL_WRITE/DELETE)

Так как HP-core не имеет прямого доступа к FRAM:

1. HP вычисляет ECDH shared secret
2. HP шифрует секрет: `AES-128-ECB(secret, MC_MASTER_KEY)`
3. HP заполняет `lp_acl_cmd_data[65]` и `lp_acl_cmd_slot`
4. HP выставляет `command = LP_CMD_ACL_WRITE`
5. HP вызывает `ulp_lp_core_sw_intr_trigger()`
6. LP читает команду, записывает в FRAM по SPI, обновляет индекс
7. LP сбрасывает `command = LP_CMD_NONE`
8. HP ждёт сброса команды под `s_lp_command_mutex` с bounded timeout (`CONFIG_MESHOK_LP_CMD_TIMEOUT_MS`, 2000 мс по умолчанию). На стороне HP ACL-запросы для фоновых изменений списка выполняет отдельная задача `mc_acl_task` (не `storage_task` и не под `s_storage_mutex`).

---

## 8. Приоритизация LP-cache контактов

Перед сном HP-core заполняет таблицу `lp_contacts[32]` (pre-computed ECDH secrets) в shared memory:

1. Только контакты `MC_CONTACT_CHAT` (repeater/room/sensor исключаются)
2. Сначала **favorite** контакты
3. Затем остальные chat-контакты
4. Внутри группы: больше `unread_count` → позже `last_seen` → больше `total_msgs`

---

## 9. Файлы реализации

| Файл | Назначение |
|------|------------|
| `main/lp_core/lp_core_fram.c/h` | Драйвер FRAM SPI |
| `main/lp_core/lp_core_acl.c/h` | ACL: индексация, поиск, pending pipeline |
| `main/meshcore_shared.h` | Layout ACL в shared memory |
| `main/meshcore_crypto_shared.h` | MC_MASTER_KEY |
| `main/meshcore_storage.c` | Синхронизация HP → LP (proxy write) |
| `main/meshcore_manager.c` | API для прокси-команд |

---

## 10. Связанные документы

- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура
- [LP_CORE.md](LP_CORE.md) — прошивка LP-core
- [SHARED_MEMORY.md](SHARED_MEMORY.md) — карта shared memory
- [PINOUT.md](PINOUT.md) — конфигурация GPIO
- [ACK_DEFERRED.md](ACK_DEFERRED.md) — отложенный ACK: полный жизненный цикл
