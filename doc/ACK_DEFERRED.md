# Отложенный ACK — полный жизненный цикл

**Дата обновления:** 2026-06-04
**Источники:** `main/lp_core/lp_core_meshcore.c`, `main/lp_core/lp_core_acl.c/h`, `main/meshcore_shared.h`, `main/main.cpp`

---

## 1. Обзор

Когда LP-core получает TXT_MSG от контакта, секрет которого ещё не записан в ACL FRAM, LP-core не может расшифровать сообщение и отправить ACK немедленно. Вместо этого пакет сохраняется в pending-очереди в LP RAM, HP-core пробуждается для вычисления ECDH, и после записи секрета в FRAM LP-core автоматически отправляет отложенный ACK.

См. также:
- [MESSAGE_FLOW.md](MESSAGE_FLOW.md) секция 3.5 — обзор ACK-генерации и пути пакета
- [FRAM.md](FRAM.md) секция 4 — структуры pending pipeline и proxy-write протокол

---

## 2. Состояния контакта

| Состояние | Где хранится | Что возможно |
|-----------|-------------|--------------|
| **Неизвестен** | Нигде | ADVERT обрабатывается фильтром, TXT_MSG дропается |
| **Pending ECDH** | `s_pending_ecdh[16]` в LP RAM | ADVERT принят, TXT_MSG проходит фильтр, но ACK невозможен |
| **Pending ACK** | `s_pending_ack[2]` в LP RAM | TXT_MSG сохранён, ожидает записи секрета от HP |
| **Активен (ACL)** | FRAM + `lp_acl_index[256]` в LP RAM | Полная обработка: decrypt + ACK |

---

## 3. Пошаговый процесс

### Шаг 1: Обнаружение нового контакта (ADVERT)

1. LP-core принимает ADVERT через SX1262 (DIO1 interrupt → `process_sx1262_irq()`)
2. `filter_packet()` валидирует `contact_type` (1=chat, 2=repeater, 3=room, 4=sensor) — значения 0 и >4 отбрасываются
3. Для известных контактов (`lp_acl_exists()` возвращает true) — ADVERT всегда принимается (HP-core обновляет `last_seen`)
4. Для **новых** контактов проверяется `config_auto_add_mode`:
   - `MC_AUTO_ADD_ALL` — принимаются все валидные типы
   - `MC_AUTO_ADD_CHAT` — только `contact_type == 1`
   - `MC_AUTO_ADD_REPEATERS` — только `contact_type == 2`
   - `MC_AUTO_ADD_NONE` — все отклоняются
5. Если ADVERT принят и `contact_type == MC_CONTACT_CHAT`:
   - `lp_acl_add_pending_ecdh(src_hash, pub_key32)` — добавляет `src_hash` (первый байт публичного ключа) в циклический буфер `s_pending_ecdh[16]` в LP RAM **и одновременно зеркалирует** запись в `meshcore_shared.pending_ecdh[]` (инкрементируя `pending_ecdh_count`), чтобы HP-core мог прочитать полные 32 байта публичного ключа при раннем пробуждении.
   - Дубликаты не добавляются (проверка `lp_acl_is_pending_ecdh()`).

### Шаг 2: Получение TXT_MSG от нового контакта

6. При следующем TXT_MSG от того же отправителя `filter_packet()` проверяет фильтр для unicast-типов:
   - `payload[0]` (dest_hash) совпадает с `identity_hash` — сообщение адресовано нам
   - Если `auto_add_mode != MC_AUTO_ADD_ALL` — проверяет `lp_acl_exists(src_prefix) || lp_acl_is_pending_ecdh(src_prefix)` — отправитель в списке ожидающих
7. Пакет проходит дедупликацию (`lp_seen_packet()`)
8. `store_packet()` сохраняет пакет в RAM-буфер (`buffer[2048]`)

### Шаг 3: Попытка сгенерировать ACK (неудачная)

9. Сразу после записи вызывается `lp_handle_txt_msg_ack(raw, raw_len)`
10. Функция парсит заголовок: `route`, `has_tc`, `path_len_enc`, `path_bytes`
11. Вычисляет три кандидата размера хеша для поиска: `[default_from_settings, preferred_from_packet, remaining]`
12. Для каждого `hash_size` пытается найти секрет:
    - `src_hash_prefix = raw[idx + hash_size]` (первый байт публичного ключа отправителя)
    - `lp_acl_get_secret(src_hash_prefix, NULL, matched_pub, secret)` — ищет в MRU-кеше (3 записи), затем в `lp_acl_index[256]`, затем в FRAM
    - Секрет **не найден** — контакт ещё не записан в ACL FRAM

### Шаг 4: Сохранение в pending-очередь

13. `acl_found = false` → попадает в блок обработки неизвестного отправителя
14. Проверяет `lp_acl_is_pending_ecdh(src_hash_prefix)` → **true** (этот контакт уже в списке ожидающих ECDH)
15. `lp_acl_add_pending_ack(raw, raw_len, src_hash_prefix)`:
    - Копирует raw-пакет (до 64 байт) в свободный слот `s_pending_ack[2]`
    - Сохраняет `len`, `src_hash`, `is_valid = true`
    - Если оба слота заняты → возвращает false, пакет теряется
16. LP-core будит HP-core: `wakeup_reason = WAKEUP_REASON_NEW_CONTACT` → `ulp_lp_core_wakeup_main_processor()`
17. `lp_ack_fail++`, функция возвращается — ACK не отправлен

### Шаг 5: HP-core вычисляет ECDH (раннее пробуждение)

18. HP-core просыпается, `app_main()` в `main.cpp` вызывает `esp_sleep_get_wakeup_cause()` → `ESP_SLEEP_WAKEUP_ULP`.
19. Читает `early_shared->wakeup_reason == WAKEUP_REASON_NEW_CONTACT` (сразу после `nvs_flash_init()`, **до** SPIFFS/SD/LVGL/display).
20. Вызывает `handle_new_contact_wakeup()` (см. [MESSAGE_FLOW.md](MESSAGE_FLOW.md) §5a):
    - Bail-out checks: `lp_acl_initialized == 0` или `meshcore_storage_load_identity_only()` вернул `false` → `return` в полный boot-путь.
    - `hp_core_active = 1` — LP знает, что HP активен.
    - Для каждой записи `pending_ecdh[0..pending_ecdh_count-1]` (зеркало из shared memory, заполненное `lp_acl_add_pending_ecdh()`):
      - **Дубликат-защита**: `lp_acl_index[prefix] != 0xFFFF` → skip (уже в ACL с предыдущего wakeup).
      - **ECDH**: `meshcore_storage_shared_secret(secret, pub_key)` — Ed25519 key exchange (~50 мс).
      - **Шифрование секрета**: `meshcore_storage_encrypt_master_secret(enc_secret, secret)` — `mc_aes128_encrypt(MC_MASTER_KEY, enc_secret, secret)`.
      - **Wipe plaintext**: `memset(secret, 0, 32)`.
      - **Выбор слота**: линейный поиск `lp_acl_index[s] == 0xFFFF` (0..`MC_ACL_MAX_CONTACTS-1`).
      - **Запись через LP**: `meshcore_manager_acl_write(slot, pub_key, enc_secret)` выставляет `lp_acl_cmd_slot`, копирует `[pub_key:32][enc_secret:32]` в `lp_acl_cmd_data[64]`, ставит `command = LP_CMD_ACL_WRITE`, вызывает `ulp_lp_core_sw_intr_trigger()` и ждёт `lp_acl_result != PENDING`.
      - **Wipe ciphertext**: `memset(enc_secret, 0, 32)`.
    - Очистка: `pending_ecdh_count = 0`, `wakeup_reason = NONE`, `sleep_button_pending = 0`, `hp_core_active = 0`.
    - `command = LP_CMD_DUMP_DONE` + SW interrupt + `vTaskDelay(10ms)`.
    - `esp_sleep_enable_ulp_wakeup()` + `esp_deep_sleep_start()` — HP уходит обратно в сон, **не запуская** SPIFFS/SD/LVGL/BLE.

**Тайминг:** ~80-100 мс на один контакт (NVS 5 мс + ECDH 50 мс + LP mailbox round-trip + FRAM SPI 15 мс). Даже при полном pending_ecdh[16] весь цикл занимает <1 с, что укладывается в ACK-таймаут отправителя (~500-1000 мс для первых контактов).

**Fallback:** если условия bail-out сработали (например, первый холодный старт без ключа в NVS), handler делает `return` и HP продолжает обычный boot — ECDH будет вычислен в рамках `meshcore_storage_sync_acl_all()` на более позднем этапе.

### Шаг 6: LP-core записывает ACL и триггерит pending ACK

21. LP-core получает `LP_EVENT_SW_CMD`, вызывает `handle_command()`
22. Обработчик `LP_CMD_ACL_WRITE`:
    - `fram_write(addr, lp_acl_cmd_data, 65)` — запись в FRAM по SPI
    - Верификация: читает обратно и сравнивает с исходными данными
    - `lp_acl_update_slot(slot)` — обновляет `lp_acl_index[pub_key[0]] = slot`
    - **`lp_acl_trigger_pending_acks(lp_acl_cmd_data[0])`** — передаёт `src_hash`

### Шаг 7: Повторная попытка ACK (успешная)

23. `lp_acl_trigger_pending_acks()` проходит по `s_pending_ack[2]`, ищет слот с совпадающим `src_hash`
24. Вызывает `lp_handle_txt_msg_ack(packet, len)` — **повторно**, уже с сохранённой копией оригинального пакета
25. Теперь `lp_acl_get_secret()` **находит** секрет в ACL-индексе (запись уже во FRAM):
    - Читает `enc_secret[32]` из FRAM
    - `lp_aes128_ecb_decrypt(MC_MASTER_KEY, out_secret, enc_secret, 32)` — расшифровка
    - Обновляет MRU-кеш
26. `lp_mac_then_decrypt(secret, dec_buf, enc_data, enc_len)` — HMAC-SHA256 верификация + AES-CBC расшифровка → `dec_len > 5`
27. Парсит decrypted payload: `[timestamp:4][attempt:1][text...]`
28. Проверяет `txt_flags == 0` (plain text) — на текстовые сообщения отправляется ACK, на другие типы — нет
29. Вычисляет ACK CRC: `SHA256(dec_data[0..4+text_len] || sender_pub_key)[0..3]`

### Шаг 8: Формирование и отправка ACK

30. Собирает ACK-пакет в `s_lp_ack_buf[]`:
    ```
    [header:1]  = (MC_TYPE_ACK << 2) | route
    [path:1+N]  = оригинальный path_len_enc + path bytes (для DIRECT)
                  или path_len=0 (для FLOOD)
    [crc:4]     = ack_crc
    ```
31. `s_lp_ack_len = total_length`, `s_lp_ack_pending = true`
32. `lp_acl_trigger_pending_acks()` очищает слот `s_pending_ack[i].is_valid = false` и удаляет контакт из `s_pending_ecdh[]`

### Шаг 9: Физическая отправка

33. `lp_send_pending_ack()` вызывается в главном цикле после обработки событий (DIO1 или SW_CMD)
34. Проверки перед отправкой:
    - `s_lp_ack_pending == true`
    - `s_flag_tx_active == false` (TX не идёт)
    - `meshcore_shared.command != LP_CMD_TX_PACKET` (HP не передаёт свой пакет)
35. `sx_start_tx(s_lp_ack_buf, s_lp_ack_len, 5000)` — запуск TX через SX1262
36. `s_lp_ack_in_progress = true`, `s_lp_ack_pending = false`, `lp_ack_sent++`

---

## 4. Ограничения и граничные случаи

### Ёмкость pending-очереди

- `MC_ACL_PENDING_ACK_SIZE = 2` — только **2 пакета** могут ждать ACK в LP RAM
- `MC_ACL_PENDING_ECDH_SIZE = 16` — до 16 контактов в списке ожидающих ECDH
- Если оба ACK-слота заняты и приходит 3-й TXT_MSG от нового контакта — `lp_acl_add_pending_ack()` вернёт false, пакет **теряется без ACK**

### Обрезка пакета

- Пакет в `s_pending_ack` обрезается до 64 байт (`if (len > 64) len = 64`)
- Этого достаточно для ACK: используются только header + path + payload для CRC, а payload уже расшифрован отдельно
- Полный raw-пакет может быть до 255 байт, но для формирования ACK это не требуется

### Потеря при перезагрузке

- Pending-буферы (`s_pending_ack`, `s_pending_ecdh`) находятся в LP RAM — **не переживают reboot**
- После перезагрузки LP-core перестраивает ACL-индекс из FRAM, но pending-очереди пусты
- Если HP-core не успел записать ECDH до перезагрузки — пакет потерян

### Конфликт с HP TX

- `lp_send_pending_ack()` проверяет `meshcore_shared.command != LP_CMD_TX_PACKET`
- Если HP-core передаёт свой пакет, ACK ждёт следующего цикла
- Это предотвращает конфликт на SPI-шине SX1262

### Только plain text

- ACK отправляется только для `txt_flags == 0` (plain text messages)
- Другие типы расшифрованных сообщений (binary, location и т.д.) не получают ACK от LP-core

---

## 5. Диагностика

| Счётчик в shared memory | Описание |
|------------------------|----------|
| `lp_ack_sent` | Успешно отправленных ACK |
| `lp_ack_fail` | Неудачных попыток (нет секрета, не plain text и т.д.) |
| `lp_dedup_hits` | Дубликатов, отброшенных до ACK |

---

## 6. Связанные документы

- [MESSAGE_FLOW.md](MESSAGE_FLOW.md) — обзор потока сообщений, секция 3.5 (ACK-генерация)
- [FRAM.md](FRAM.md) — FRAM карта памяти, секция 4 (pending pipeline), секция 7 (proxy-write)
- [LP_CORE.md](LP_CORE.md) — архитектура LP-core, секция 7 (генерация ACK), секция 8 (SX1262 конфигурация)
- [ARCHITECTURE.md](ARCHITECTURE.md) — общая архитектура, секция 6 (IPC)
