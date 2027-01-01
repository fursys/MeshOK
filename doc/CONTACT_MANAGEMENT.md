# Автоматическое управление контактами

**Фильтрация ADVERT-пакетов на LP-core и LRU-вытеснение на HP-core**

---

## Содержание

1. [Обзор](#1-обзор)
2. [Режимы auto-add](#2-режимы-auto-add)
3. [Фильтрация ADVERT на LP-core](#3-фильтрация-advert-на-lp-core)
4. [Обработка ADVERT на HP-core](#4-обработка-advert-на-hp-core)
5. [Вытеснение контактов при переполнении](#5-вытеснение-контактов-при-переполнении)
6. [Ручное удаление и избранное](#6-ручное-удаление-и-избранное)
7. [Синхронизация между ядрами](#7-синхронизация-между-ядрами)

---

## 1. Обзор

Управление контактами в MeshOK построено по принципу **двухуровневой фильтрации**:

1. **LP-core** (ULP RISC-V) принимает решение на уровне приёма пакета из эфира.
   Неподходящие ADVERT отбрасываются ещё до записи в RAM-буфер — это экономит
   место в кольцевом буфере и снижает количество пробуждений HP-core.
2. **HP-core** (FreeRTOS) обрабатывает только те ADVERT, которые уже прошли
   фильтр LP, и отвечает за вытеснение контактов из списка при его заполнении.

Такой подход гарантирует:

- минимальный трафик между ядрами (LP не будит HP «мусорными» ADVERT);
- единое место принятия решения по auto-add (LP-core, функция `filter_packet`);
- защиту избранных контактов от автоматического удаления (HP-core).

Исходные файлы:

| Файл | Ответственность |
|------|----------------|
| `main/lp_core/lp_core_meshcore.c` | `filter_packet()` — приём/отбрасывание ADVERT |
| `main/meshcore_storage.c`        | `meshcore_storage_add_contact()` — добавление/вытеснение |
| `main/meshcore_shared.h`         | Константы `MC_AUTO_ADD_*`, `MC_CONTACT_*` |

---

## 2. Режимы auto-add

Параметр **Auto-add contacts from advert** в Settings приложения MeshCore
сохраняется в NVS (`nvs_namespace` → ключ `auto_add`) и синхронизируется
с LP-core через поле `config_auto_add_mode` в shared memory.

| Значение | Константа              | Поведение                                                       |
|----------|------------------------|-----------------------------------------------------------------|
| 0        | `MC_AUTO_ADD_NONE`     | Не добавлять новые контакты. Обновляются только существующие.   |
| 1        | `MC_AUTO_ADD_ALL`      | Добавлять все типы контактов (значение по умолчанию).           |
| 2        | `MC_AUTO_ADD_REPEATERS`| Автоматически добавлять только репитеры (`MC_CONTACT_REPEATER`).|
| 3        | `MC_AUTO_ADD_CHAT`     | Автоматически добавлять только чат-пользователей (`MC_CONTACT_CHAT`).|

Константы типов контактов (`meshcore_shared.h`):

```
MC_CONTACT_CHAT       1
MC_CONTACT_REPEATER   2
MC_CONTACT_ROOM       3
MC_CONTACT_SENSOR     4
```

Изменение режима производится функцией `meshcore_storage_set_auto_add_mode()`:

- валидация диапазона (`> MC_AUTO_ADD_CHAT` → сброс в `MC_AUTO_ADD_ALL`);
- сохранение в NVS (`nvs_set_u8` + `nvs_commit`);
- запись в `meshcore_shared.config_auto_add_mode` — LP-core увидит новое
  значение при приёме следующего пакета.

---

## 3. Фильтрация ADVERT на LP-core

Функция `filter_packet()` в `lp_core/lp_core_meshcore.c` обрабатывает
ADVERT-пакеты в ветке `MC_TYPE_ADVERT`. Wire-формат полезной нагрузки:

```
[pub_key:32][timestamp:4][signature:64][app_data...]
                                  ↑ offset = 100
app_data[0] = flags
  bits[3:0] = тип контакта (1=chat, 2=repeater, 3=room, 4=sensor)
  bit 0x10  = есть lat/lon (8 байт)
  bit 0x20  = есть feat1   (2 байта)
  bit 0x40  = есть feat2   (2 байта)
  bit 0x80  = есть имя     (до конца пакета)
```

**Отсечение собственной рекламы.** Ретранслятор возвращает нашу же ADVERT,
и без фильтра устройство добавило бы себя в книгу контактов и каждый цикл
будило бы HP-core. LP-core сравнивает **все 32 байта** `pub_key` с
`meshcore_shared.self_pub_key` (заполняет HP-core, см. п.7); сравнение по
1-байтному `identity_hash` неприменимо — оно отбрасывало бы чужие рекламы
на коллизиях 1/256. Пока HP-core не опубликовал ключ
(`self_pub_key_valid == 0`), проверка пропускается. Проверка выполняется
до валидации типа контакта, поэтому своя реклама не попадает ни в RAM
ring buffer, ни в `lp_pending_ecdh`, ни в очередь пробуждений HP.

**Валидация типа контакта.** Если младшие 4 бита `flags` равны `0` или
превышают `MC_CONTACT_SENSOR` (4), ADVERT считается некорректным и
**отбрасывается без обработки** — не попадает в RAM-буфер и не доходит
до HP-core. Значение «0 = CHAT по умолчанию» больше не поддерживается.

**Обход фильтра для известных отправителей.** После валидации типа LP
выполняет быстрый поиск `lp_acl_exists(pub_key[0])` по таблице
`lp_acl_index[]` в LP RAM (без обращения к FRAM). Если отправитель уже
есть в ACL:
- ADVERT принимается **вне зависимости от `config_auto_add_mode`**;
- HP-core получит пакет и обновит поля контакта (`last_seen`, `name`,
  `path_length`, `last_snr`);
- отправитель **не** добавляется в `lp_pending_ecdh` — его ECDH-секрет
  уже хранится во FRAM.

Таким образом параметр auto-add управляет только **новыми** контактами.

Логика принятия решения (после успешной валидации типа):

```c
bool known = lp_acl_exists(pub_key[0]);
bool accept = known;
if (!accept) {
    switch (config_auto_add_mode) {
    case ALL:       accept = true;                   break;
    case CHAT:      accept = (type == CHAT);         break;
    case REPEATERS: accept = (type == REPEATER);     break;
    case NONE:
    default:        accept = false;                  break;
    }
}
if (accept && !known && type == CHAT)
    lp_acl_add_pending_ecdh(pub_key[0]);
```

Дополнительно для **новых Chat**-контактов (прошедших фильтр и отсутствующих
в ACL):

- вызывается `lp_acl_add_pending_ecdh(first_payload_byte)` — отправитель
  добавляется в очередь pending-ECDH (до 16 записей);
- это позволяет LP-core позже отправить ACK от имени нового контакта сразу
  после того, как HP-core вычислит ECDH-секрет и запишет его во FRAM.

Пакеты, не прошедшие фильтр:

- не записываются в RAM ring buffer;
- не приводят к пробуждению HP-core;
- не увеличивают `filtered_count` / `rx_packet_count`.

> Примечание. Остальные типы пакетов (`ACK`, `CONTROL`, `TRACE`, `MULTIPART`)
> всегда принимаются LP-core и не подчиняются `config_auto_add_mode`.

---

## 4. Обработка ADVERT на HP-core

Функция `meshcore_storage_process_raw_packet()` в `meshcore_storage.c`
обрабатывает ADVERT в ветке `MC_TYPE_ADVERT`. К этому моменту пакет уже прошёл
фильтр LP-core, поэтому HP-core **не проверяет** `s_auto_add_mode` повторно —
любой пришедший ADVERT считается одобренным.

Последовательность обработки:

1. Извлечение `pub_key[32]`, `timestamp[4]`, `signature[64]`, `flags`,
   опциональных полей (lat/lon, feat1/2, name) из payload.
2. **Отсев собственной рекламы.** `pub_key` сравнивается с `s_identity.pub_key`
   целиком (32 байта); совпадение — пакет отбрасывается (`ADVERT: received our
   own advertisement, ignored`, уровень DEBUG). Основную фильтрацию выполняет
   LP-core по `self_pub_key` из shared memory (п.3, п.7), поэтому сюда своя
   реклама в нормальном режиме не доходит. Проверка на HP закрывает пакет,
   записанный в буфер **до** публикации ключа (первая загрузка, сгенерированная
   заново идентичность), и записи, попавшие в `pending_ecdh[]` в том же окне —
   `handle_new_contact_wakeup()` пропускает такие элементы аналогично.
3. **Проверка подписи ADVERT.** `app_data` сначала усекается до
   `MC_ADVERT_MAX_APPDATA = 32` байт — это соответствие константе
   `MAX_ADVERT_DATA_SIZE` в MeshCore, которую соблюдает и отправитель.
   Затем `advert_signature_ok()` собирает сообщение
   `pub_key || timestamp || app_data` (тот же порядок, что и в
   `meshcore_tx_build_advert()`) и вызывает `ed25519_verify()` из
   `components/ed25519` (возвращает 1 = подпись корректна).
   advertising с неподтверждённой подписью **отбрасывается целиком**:
   контакт не создаётся и не обновляется, в лог идёт
   `ADVERT: forged signature, dropped`. Поведение повторяет
   `Mesh::onRecvPacket()` эталонной реализации (`src/Mesh.cpp`) и закрывает
   подмену имени и типа узла любым радио-отправителем.
   Стоимость проверки — порядка 0.3–1 мс на HP-core (замерено 106 мкс на
   x86_64 при `-O1` на тех же исходниках ed25519).
4. Определение `contact_type` по младшим 4 битам `flags`.
5. Проверка существования контакта через `meshcore_storage_find_contact()`.
6. Вызов `meshcore_storage_add_contact()` — функция либо обновляет
   существующий контакт, либо добавляет новый (возможно, вытесняя старый).
7. Уведомление UI через `s_advert_callback` (если зарегистрирован) с флагом
   `is_new`, вычисленным до добавления.

> Проверка подписи выполняется на HP-core и только в этом пути. Ранний
> wakeup (`handle_new_contact_wakeup()` в `main.cpp`) получает из LP-core
> лишь `pub_key` непроверенной рекламы (`pending_ecdh[]` не содержит
> timestamp и подпись), поэтому ECDH-секрет и запись в ACL там создаются
> без верификации. Полное закрытие этого пути требует переноса подписи в
> `mc_pending_ecdh_entry` (см. спецификацию протокола MeshCore (https://github.com/meshcore-dev/MeshCore)).

Обновление существующего контакта всегда выполняется при приходе ADVERT:
перезаписываются `pub_key`, `name` (если не пустое), `type`, `path_length`,
`last_snr`, `last_seen`. Это позволяет поддерживать актуальные данные о
контакте, даже если режим auto-add изменился после его добавления.

---

## 5. Вытеснение контактов при переполнении

Список контактов ограничен `MC_STORE_MAX_CONTACTS = 500`. Когда приходит
новый ADVERT и список уже заполнен, HP-core применяет **LRU-вытеснение**
с защитой избранных контактов.

### 5.1. Алгоритм

Внутри `meshcore_storage_add_contact()`, после неудачной проверки
`s_contact_count >= MC_STORE_MAX_CONTACTS`:

```c
int evict_idx = -1;
uint32_t evict_last_seen = UINT32_MAX;
for (int i = 0; i < s_contact_count; i++) {
    if (s_contacts[i].flags & MC_CONTACT_FLAG_FAVORITE) continue;
    if (s_contacts[i].last_seen < evict_last_seen) {
        evict_last_seen = s_contacts[i].last_seen;
        evict_idx = i;
    }
}
```

Поиск кандидата:

- пропускаются все контакты с флагом `MC_CONTACT_FLAG_FAVORITE` (0x01);
- среди остальных выбирается контакт с **минимальным** `last_seen` — тот,
  от кого дольше всего не было сообщений (наименее недавно используемый).

### 5.2. Исключительные случаи

| Ситуация                                 | Действие                          |
|------------------------------------------|-----------------------------------|
| Есть невыделенные non-favorite контакты  | Вытесняется один, новый добавляется |
| Все контакты в «Избранном»               | Возврат `-1`, новый не добавляется |
| `last_seen` одинаковый у нескольких      | Вытесняется первый с минимальным  |

В случае отказа (все «Избранные») в лог выводится предупреждение:
```
Contact list full and all N contacts are favorites
```

### 5.3. Побочные эффекты вытесления

Вытеснение выполняется через `remove_contact_internal()` и ставит в очередь
` s_storage_queue` три фоновые операции:

| Команда                           | Назначение                                    |
|-----------------------------------|-----------------------------------------------|
| `MC_STORAGE_CMD_DELETE_FILE`      | Удалить файл сообщений контакта (`chat/<prefix>.bin`) |
| `MC_STORAGE_CMD_SAVE_CONTACTS`    | Немедленно сохранить обновлённый список контактов |
| `MC_STORAGE_CMD_LP_ACL_SYNC_RANGE`| Синхронизировать сдвинутые контакты с LP-core ACL (FRAM) |

После `memmove` контакты с индексами `[evict_idx+1, old_count)` сдвигаются
на одну позицию вниз — фоновая задача `LP_ACL_SYNC_RANGE` перечитает их
и обновит слоты во FRAM, чтобы ACL-индекс LP-core остался консистентным.

---

## 6. Ручное удаление и избранное

### 6.1. Избранные контакты

Флаг `MC_CONTACT_FLAG_FAVORITE` устанавливается из UI (или через
`meshcore_storage_set_contact_favorite(index, true)`).

Избранные контакты:

- **не вытесняются** автоматически при переполнении списка;
- **приоритетно** попадают в таблицу предвычисленных ECDH-секретов на LP-core
  перед сном HP-core (`lp_contacts[32]`, см. `FRAM.md` §6);
- сохраняются в `contacts.bin` вместе с флагом и восстанавливаются после
  перезагрузки.

### 6.2. Ручное удаление

Функция `meshcore_storage_remove_contact(index)` выполняет те же действия,
что и вытеснение, но без поиска кандидата — удаляется контакт по указанному
индексу. Вызов доступен из UI (свайп контакта) и из CLI.

---

## 7. Синхронизация между ядрами

| Сущность                     | Где хранится            | Кто пишет        | Кто читшает      |
|------------------------------|-------------------------|------------------|------------------|
| `config_auto_add_mode`       | Shared memory (LP RAM)  | HP (Settings)    | LP (фильтр)      |
| `self_pub_key[32]` + `self_pub_key_valid` | Shared memory (LP RAM) | HP (`meshcore_set_self_identity()`) | LP (отсев своей ADVERT) |
| Список контактов `s_contacts[]` | HP RAM + `contacts.bin` | HP               | —                |
| LP ACL (FRAM, 512 слотов)    | FRAM                    | LP (по команде HP)| LP (decrypt/ACK) |
| `lp_pending_ecdh[16]`        | LP RAM                  | LP               | HP (при пробуждении) |

Цикл обновления режима:

1. Пользователь меняет параметр в Settings → BLE-команда на HP.
2. HP вызывает `meshcore_storage_set_auto_add_mode(mode)`.
3. Функция пишет в NVS и обновляет `meshcore_shared.config_auto_add_mode`.
4. LP-core при следующем `filter_packet()` читает актуальное значение.

Цикл обработки ADVERT на LP-core:

1. HP при загрузке публикует LP-core свой публичный ключ:
   `meshcore_set_self_identity(id->pub_key)` → `self_pub_key` +
   `identity_hash`. То же делает ранний wakeup (`handle_new_contact_wakeup`).
2. LP принимает ADVERT → сравнивает 32 байта `pub_key` с `self_pub_key`
   (своя — отбрасывается), затем `filter_packet()` проверяет тип контакта
   (отбрасывает `0` и `> MC_CONTACT_SENSOR`).
3. `lp_acl_exists(pub_key[0])` — быстрый поиск в `lp_acl_index[]` (LP RAM).
4. Если отправитель **уже в ACL** → пакет принимается сразу, без учёта
   `config_auto_add_mode`, и НЕ добавляется в `lp_pending_ecdh`.
5. Иначе (новый контакт) → фильтр по `config_auto_add_mode`. При успехе
   для Chat-контакта вызывается `lp_acl_add_pending_ecdh(src_hash)`.
6. Пакет кладётся в RAM ring buffer (или во FRAM при переполнении).
7. LP будит HP (`WAKEUP_REASON_BUFFER_FULL` или по расписанию drain).
8. HP вызывает `meshcore_drain_buffer()` → `meshcore_storage_process_raw_packet()`.
9. `meshcore_storage_add_contact()` добавляет новый контакт (при необходимости
   вытесняя не-избранный с самым старым `last_seen`) или обновляет существующий
   (`last_seen`, `name`, `path_length`, `last_snr`).
10. Для новых контактов: HP вычисляет ECDH, шифрует секрет → `LP_CMD_ACL_WRITE`.
11. LP записывает `enc_secret` во FRAM → контакт появляется в `lp_acl_index`.
12. LP проверяет `lp_pending_ack` и отправляет отложенные ACK новому контакту.

---

## 8. Диагностика

В логах HP-core (TAG=`MC_STORE`) можно встретить следующие сообщения:

| Сообщение                                              | Когда                                         |
|--------------------------------------------------------|-----------------------------------------------|
| `ADVERT: 'name' type=N flags=0xNN hops=N snr=N new=N`  | Обработан ADVERT (new=1 — создан новый контакт)|
| `ADVERT: forged signature, dropped (prefix=NNNN, app_len=N)` | Подпись ADVERT не прошла `ed25519_verify`, пакет отброшен |
| `ADVERT: received our own advertisement, ignored` (DEBUG) | HP-бэклоп: своя реклама из буфера, заполненного до публикации ключа |
| `early ECDH: skip own pub_key` (DEBUG) | Своя запись в `pending_ecdh[]`, отклонённая на раннем wakeup |
| `Contact list full: evicting 'name' (last_seen=N) for new ADVERT` | Вытеснение при переполнении |
| `Contact list full and all N contacts are favorites`   | Отказ в добавлении (все избранные)            |
| `Auto-add mode set to N`                               | Пользователь сменил режим                     |

В статистике LP-core (`meshcore_shared_t`):

| Поле                  | Описание                                          |
|-----------------------|---------------------------------------------------|
| `filtered_count`      | Пакеты, прошедшие фильтр (в т.ч. ADVERT)          |
| `rx_dropped`          | Пакеты, отброшенные фильтром                      |
| `lp_reject_type`      | Тип последнего отброшенного пакета                |
| `lp_reject_hash`      | Первый байт payload отброшенного пакета           |
