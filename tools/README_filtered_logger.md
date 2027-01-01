# MeshCore Filtered Packet Logger

Инструмент для мониторинга и фильтрации сырых LoRa пакетов MeshCore, получаемых через USB serial (Companion протокол).

## Установка

```bash
# Активируйте виртуальное окружение
# Активируйте свой Python venv (при необходимости) или используйте системный python3

# Установите зависимость для расшифровки
pip install pycryptodome pyserial
```

## Быстрый старт

```bash
python3 filtered_logger.py /dev/ttyACM1
```

Выводит все входящие пакеты без фильтрации.

## Фильтрация по типу пакета

```bash
# Только ADVERT (объявления узлов)
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT

# Только групповые сообщения
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT

# Личные сообщения
python3 filtered_logger.py /dev/ttyACM1 --type TXT_MSG

# Несколько типов одновременно
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT GRP_TXT ACK
```

### Доступные типы пакетов

| Тип | Описание |
|-----|----------|
| `ADVERT` | Объявление узла (не зашифрован, содержит имя и pubkey) |
| `GRP_TXT` | Групповое текстовое сообщение (зашифрован) |
| `TXT_MSG` | Личное текстовое сообщение (зашифрован) |
| `REQ` | Запрос |
| `RESPONSE` | Ответ |
| `ACK` | Подтверждение доставки |
| `SENSOR_DATA` | Данные сенсора |
| `LOCATION` | Информация о местоположении |
| `ROUTE_REPLY` | Ответ маршрутизации |
| `ROUTE_REQUEST` | Запрос маршрута |
| `REPEATER_ADV` | Объявление репитера |

## Фильтрация по публичному ключу

Фильтрует ADVERT пакеты по префиксу публичного ключа Ed25519 (первые байты payload):

```bash
# По первым 2 байтам
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --pubkey ab12

# По первым 4 байтам
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --pubkey ab12cd34

# По первым 8 байтам (более точная фильтрация)
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --pubkey ab12cd34ef567890
```

> **Примечание:** Pubkey можно узнать из вывода скрипта — он отображается для каждого ADVERT пакета.

## Фильтрация по имени отправителя

### Для ADVERT пакетов

Имя извлекается напрямую из сырого пакета (не зашифрован):

```bash
# ADVERT от узла "MySensor"
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --name "MySensor"

# Частичное совпадение (все узлы с "sensor" в имени)
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --name "sensor"
```

### Для GRP_TXT (групповые сообщения)

Имя извлекается **после расшифровки** — необходимо указать секрет канала:

```bash
# Групповые сообщения от "Alice" в публичном канале
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --channel public --name "Alice"
```

## Расшифровка групповых сообщений

GRP_TXT пакеты зашифрованы AES-128. Для расшифровки нужен 16-байтный секрет канала.

### Публичный канал (по умолчанию)

```bash
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --channel public
```

### Хештег каналы

Секрет вычисляется как `sha256("#channel_name")[:16]`:

```bash
# Канал #test
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --hashtag test

# Канал #general
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --hashtag general

# Несколько хештегов
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --hashtag test --hashtag news --hashtag alerts
```

### Произвольный секрет

```bash
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT \
    --channel-secret 00112233445566778899aabbccddeeff
```

### Комбинация каналов

```bash
# Публичный + хештег + произвольный секрет
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT \
    --channel public \
    --hashtag test \
    --channel-secret 00112233445566778899aabbccddeeff
```

## Комбинирование фильтров

Фильтры складываются — пакет должен соответствовать **всем** указанным условиям:

```bash
# ADVERT от конкретного узла по pubkey
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --pubkey ab12

# ADVERT с определённым именем
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --name "MyNode"

# Групповые сообщения из публичного канала от конкретного отправителя
python3 filtered_logger.py /dev/ttyACM1 --type GRP_TXT --channel public --name "Alice"

# ADVERT и GRP_TXT от узла "sensor" (ADVERT по имени, GRP_TXT по расшифровке)
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT GRP_TXT \
    --channel public --name "sensor"

# Все пакеты, фильтр только по pubkey (только ADVERT пройдут)
python3 filtered_logger.py /dev/ttyACM1 --pubkey ab12
```

## Дополнительные опции

### Полная hex-дамп пакетов

```bash
python3 filtered_logger.py /dev/ttyACM1 --type ADVERT --hex
```

### Режим отладки (показывает все фреймы)

```bash
python3 filtered_logger.py /dev/ttyACM1 --debug
```

## Вывод скрипта

### ADVERT пакет

```
[#1] [15:30:45] SNR=+8.5dB  RSSI=-72dBm  |  FLOOD  ADVERT  v0  name='MySensor'  type=SENSOR  pubkey=ab12cd34...
```

| Поле | Описание |
|------|----------|
| `#1` | Номер отфильтрованного пакета |
| `SNR` | Отношение сигнал/шум (dB) |
| `RSSI` | Уровень приёма (dBm) |
| `FLOOD` | Тип маршрутизации (FLOOD/DIRECT/TRANS_FLOOD/TRANS_DIRECT) |
| `name` | Имя узла (если есть в ADVERT) |
| `type` | Тип узла: CHAT, REPEATER, ROOM, SENSOR |
| `pubkey` | Префикс публичного ключа Ed25519 |

### Расшифрованный GRP_TXT

```
[#2] [15:30:47] SNR=+6.2dB  RSSI=-80dBm  |  FLOOD  GRP_TXT  v0  ch_hash=0x4A  from='Alice'  msg='Привет всем!'
```

| Поле | Описание |
|------|----------|
| `ch_hash` | Хеш канала (1 байт) |
| `from` | Имя отправителя (извлекается после расшифровки) |
| `msg` | Текст сообщения |

### Если расшифровка не удалась

```
[#3] [15:30:50] SNR=+5.0dB  RSSI=-85dBm  |  FLOOD  GRP_TXT  v0  ch_hash=0x4A  [no channel secret]
```

`[no channel secret]` — секрет для этого канала не задан. Добавьте его через `--channel` или `--channel-secret`.

## Статистика при завершении

По Ctrl+C скрипт выводит статистику:

```
============================================================
Статистика:
  Сырых пакетов всего:  1523
  После фильтрации:     47
  Других сообщений:     12
============================================================
```

## Как это работает

1. Скрипт подключается к устройству через USB serial (115200 baud)
2. Отправляет `CMD_APP_START` для инициализации соединения
3. Устройство отправляет сырые LoRa пакеты через `PUSH_CODE_LOG_RX_DATA` (0x88)
4. Каждый пакет содержит: `[SNR][RSSI][raw_packet...]`
5. Скрипт парсит заголовок пакета, применяет фильтры и выводит результат
6. Для GRP_TXT пакетов — пытается расшифровать с помощью известных секретов каналов

## Ограничения

| Тип пакета | Имя отправителя | Pubkey | Расшифровка |
|------------|----------------|--------|-------------|
| ADVERT | ✅ Извлекается напрямую | ✅ В открытом виде | Не зашифрован |
| GRP_TXT | ✅ После расшифровки | ❌ Не доступен | ✅ С секретом канала |
| TXT_MSG | ❌ Не доступен | ❌ Не доступен | ✅ С shared secret контакта |
| Остальные | ❌ | ❌ | ❌ |

- Фильтр `--name` для GRP_TXT работает **только** если указан секрет канала
- Фильтр `--pubkey` работает **только** для ADVERT пакетов
- TXT_MSG (личные сообщения) не расшифровываются — требуется shared secret, который известен только участникам переписки
