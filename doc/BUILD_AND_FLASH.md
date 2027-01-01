# Сборка и прошивка MeshOK ESP32-P4

**ESP-IDF:** строго **v6.0.1**
**Target:** `esp32p4`
**UI-стек:** LVGL **8.4.0**, ESP-Brookesia **0.4.2** (линейка под LVGL 8)

---

## 1. Требования

- Linux (проверено на Ubuntu 22.04/24.04).
- Порядка 10 ГБ свободного места на диске.
- Пользователь состоит в группе `dialout` (доступ к USB-последовательным портам). После добавления в группу нужно перелогиниться:
  ```bash
  sudo usermod -aG dialout $USER
  ```
- Инструменты `git`, `python3` и системные зависимости для ESP-IDF.

Репозиторий **самодостаточен** для сборки:
- все внешние библиотеки (`LVGL`, `ESP-Brookesia`, `esp_lvgl_port`, драйвер `esp_lcd_st7701` `2.0.3`, тач GT911 и др.) менеджер компонентов ESP-IDF скачивает из официального реестра по `main/idf_component.yml` и `dependencies.lock` в каталог `managed_components/` (версии в манифесте зафиксированы через `==`);
- кастомный BSP нашей платы уже входит в репозиторий и лежит в `third_party/esp_components/espressif__esp32_p4_function_ev_board/`;
- таблица стилей UI под экран `480×800` хранится в `main/stylesheets_480_800/`.

Никаких внешних папок рядом с репозиторием для сборки не нужно.

---

## 2. Установка ESP-IDF v6.0.1

Если ESP-IDF v6.0.1 уже установлен и окружение активировано — переходите к разделу 3.

```bash
mkdir -p ~/esp
cd ~/esp
git clone -b v6.0.1 --recursive https://github.com/espressif/esp-idf.git esp-idf
cd ~/esp/esp-idf
./install.sh esp32p4
```

Активация окружения в каждом новом терминале перед запуском `idf.py`:

```bash
source ~/esp/esp-idf/export.sh
export IDF_TARGET=esp32p4
export IDF_COMPONENT_CHECK_NEW_VERSION=false
```

Проверка версии: `idf.py --version` должен показать `ESP-IDF v6.0.1`.

---

## 3. Сборка проекта

```bash
cd <путь_к_клону>/MeshOK

# Первый раз (подтянет зависимости в managed_components/ и сгенерирует sdkconfig из sdkconfig.defaults)
idf.py reconfigure

# Сборка (прошивка HP + сборка и вшивание LP-core бинарника)
idf.py build
```

Прошивка `sdkconfig` в репозитории не хранится — при первой сборке она создаётся автоматически из `sdkconfig.defaults` и настроек по умолчанию Kconfig.

### Пост-сборочные проверки (рекомендуется)

```bash
# Проверка бюджета LP RAM и запаса стека LP-core
python3 tools/check_lp_memory.py

# Проверка архитектурных границ модулей
./tools/check_store_boundaries.sh
./tools/check_lp_gateway_boundaries.sh
./tools/check_meshcore_boundaries.sh
```

Также после успешной сборки и `idf.py` проверка `check_lp_memory.py` должна проходить с `0` ошибок. Порог запаса стека LP не ниже `1536` Б (`ULP_COPROC_RESERVE_MEM` не менять — см. раздел 7).

### Host-тесты (запускаются на ПК без устройства)

```bash
cmake -S tests/host -B /tmp/meshok_host_tests
cmake --build /tmp/meshok_host_tests -j$(nproc)
ctest --test-dir /tmp/meshok_host_tests --output-on-failure
```

---

## 4. Подключение платы и выбор USB-порта

Плата ESP32-P4 подключается по USB-C с использованием встроенного USB-Serial/JTAG (`VID:PID` = `303a:1001`).

Имена `/dev/ttyACM0`, `/dev/ttyACM1` могут меняться при переподключении или при подключении других USB-устройств. Стабильные ссылки на порты лежат в `/dev/serial/by-id/`:

```bash
ls -l /dev/serial/by-id/
# Для ESP32-P4 USB-JTAG будет ссылка вида:
# usb-Espressif_USB_JTAG_serial_debug_unit_<ваш_USB_serial>-if00 -> ../../ttyACM0
```

В командах ниже `<PORT>` — это `/dev/ttyACM0` или стабильный путь `/dev/serial/by-id/...` вашей платы.

---

## 5. Прошивка устройства

### 5.1. Первая прошивка новой (чистой) платы — обязательно полная прошивка

`app-flash` шьёт **только приложение** и не записывает загрузчик, таблицу разделов и файловую систему SPIFFS. На новой или стёртой плате прошивайте полной командой `flash`:

```bash
idf.py -p <PORT> -b 115200 flash
```

Полный `flash` записывает:
- загрузчик (`bootloader.bin` по `0x2000`);
- таблицу разделов (`partition-table.bin` по `0x8000`);
- приложение с вшитым бинарником LP-core (`esp_brookesia_demo.bin` по `0x20000`);
- образ SPIFFS (`storage.bin` по `0x720000`).

Если на плате раньше стояла другая прошивка или таблица разделов — рекомендуется сначала стереть flash целиком и повторить `flash` (внимание: `erase-flash` стирает NVS, ключи MeshCore и сохранённые настройки!):

```bash
idf.py -p <PORT> erase-flash
idf.py -p <PORT> -b 115200 flash
```

Готовый скрипт полной сборки и прошивки (по умолчанию порт `/dev/ttyACM0`, либо аргументом):

```bash
./build_flash.sh /dev/ttyACM0
```

`build_flash.sh` делает полный `idf.py flash` (с автоматическим повтором через `app-flash`, если USB-JTAG не вышел на связь после прошивки).

### 5.2. Последующие обновления прошивки — только приложение (`app-flash`)

Когда плата уже прошита и нужно обновить только код (не трогая SPIFFS и настройки):

```bash
idf.py -p <PORT> -b 115200 app-flash
```

Или скриптом (с проверкой памяти LP-core перед прошивкой):

```bash
./flash_app_only.sh -p <PORT>
./flash_app_only.sh -p <PORT> --monitor    # после прошивки сразу открыть монитор логов
./flash_app_only.sh -p <PORT> --no-build   # прошить уже собранный бинарник без пересборки
```

Опциональная защита от ошибочного порта — задайте перед запуском `EXPECTED_SERIAL` с USB-серийником именно вашей целевой платы, и скрипт откажется шить порт с другим серийником:

```bash
EXPECTED_SERIAL="<USB serial вашей платы>" ./flash_app_only.sh -p /dev/serial/by-id/<...>
```

---

## 6. Мониторинг логов

```bash
idf.py -p <PORT> monitor
# или короткий скрипт:
./monitor.sh <PORT>
```

Выход из монитора ESP-IDF: **`Ctrl+]`**.

Дополнительно есть `tools/monitor_logs.sh` (умеет сырой последовательный поток с автопереподключением или режим `idf_monitor`):

```bash
tools/monitor_logs.sh -p <PORT> --idf
tools/monitor_logs.sh -p <PORT> --raw
```

### Особенности USB-JTAG при перезапусках и сне
- Открытие последовательного порта pyserial/монитором на части настроек сброса может вызвать **тёплый сброс только HP-core** (`CHIP_USB_UART_RESET`), во время которого LP-core может остаться в неконсистентном состоянии (симптом: `loops=0` у LP). Лечение — **полное обесточивание платы** (отключить USB и батарею на ~10 с, затем подключить снова).
- В Deep Sleep встроенный USB-JTAG ESP32-P4 отключается и порт `/dev/ttyACM*` на время сна может исчезать — это нормально.

---

## 7. Конфигурация (`menuconfig`) и важные ограничения

Запуск конфигуратора:

```bash
idf.py menuconfig
```

Основные разделы:
- `Board Support Package (ESP32-P4)` — параметры платы (разрешение, буферы дисплея, SDIO/SD и т.д.).
- `MeshOK Configuration` (или имя раздела проекта в `main/Kconfig.projbuild`) — профили сборки, LP-core, режимы отладки.

### Критичные настройки, которые нельзя менять без пересчёта карты памяти
- **`CONFIG_ULP_COPROC_RESERVE_MEM=30912`** — резерв LP RAM. Максимум меню `31088`, но при `31088` линкер HP не размещает `.rtc` секции на этой плате. При любом изменении памяти LP обязательно проверять `python3 tools/check_lp_memory.py` и запас стека (не ниже порога).
- **`CONFIG_LV_USE_LARGE_COORD=y`** — обязателен для UI на 480×800 (не выключать).
- **`CONFIG_ULP_PANIC_OUTPUT_ENABLE=n`** — проект определяет свой обработчик паники LP-core; штатный должен быть выключен.

### Профиль LP UART: стендовый отладочный против полевого с GPS (важно!)
Линия `LP UART0` на `GPIO10`/`GPIO11` делится между отладочным USB-UART (FTDI) и модулем GPS (`ATGM336H`).

- По умолчанию `CONFIG_MESHOK_LP_UART_DBG_CMD=y` — **стендовый профиль** для отладки через FTDI. В нём LP парсер принимает ASCII-цифры (`'0'`, `'1'`, …) как команды сна/пробуждения. Если к `GPIO10` подключён активный GPS, его NMEA-поток будет вызывать **ложные команды сна и пробуждения**.
- **Для устройства с подключённым/запитанным GPS обязательно собирать с `CONFIG_MESHOK_LP_UART_DBG_CMD=n`** (`idf.py menuconfig` → отключить LP UART debug command). При `=n` отладочный парсер не инициализируется, а GPIO10/11 уходят во вход с подтяжкой.

### Wi-Fi / Bluetooth и ESP32-C6
В стандартной конфигурации Wi-Fi и Bluetooth **отключены**, а сопроцессор ESP32-C6 внутри модуля `JC-ESP32P4-M3` удерживается в аппаратном сбросе (`GPIO54=0` на P4 + внешний pull-down резистор `R21` 10 кОм на GND на схеме) — это снижает потребление и исключает влияние вывода C6 на линию FRAM.

Для экспериментов с включением Wi-Fi/BLE (на свой страх и риск, отдельная задача доработки) в комментариях `main/idf_component.yml` описаны закомментированные зависимости `esp_wifi_remote` / `esp_hosted`. Обратите внимание на аппаратное ограничение: внутри модуля `C6 GPIO2` соединён с `P4 GPIO6` (линией `FRAM_CS` внешней FRAM) — подробнее в [PINOUT.md](PINOUT.md).

---

## 8. Карта разделов flash (`partitions.csv`, flash 16 МБ, QIO)

| Раздел | Тип | Смещение | Размер (слот) | Назначение |
|--------|-----|----------|---------------|------------|
| Bootloader | — | `0x2000` | ~24 КБ | Загрузчик второго уровня |
| Partition Table | — | `0x8000` | ~3 КБ | Таблица разделов |
| `nvs` | data, nvs | `0xb000` | `0x6000` (24 КБ) | NVS, ключи и настройки |
| `phy_init` | data, phy | `0x11000` | `0x1000` | Калибровочные данные RF |
| `factory` | app | `0x20000` | 7 МБ (`0x700000`) | Приложение HP + встроенный LP binary (сам `.bin` ~4,4 МБ) |
| `storage` | data, spiffs | `0x720000` | 6 МБ (`0x600000`) | Файловая система SPIFFS (по умолчанию пустой образ из `spiffs/`) |

- Обычный `idf.py flash` перезаписывает `factory` и `storage` (образ SPIFFS собирается из папки `spiffs/`, которая изначально содержит только `.placeholder`).
- `app-flash` пишет только `factory` (`0x20000`) и не трогает `storage` (`0x720000`) и `nvs`.

---

## 9. Полезные команды ESP-IDF

```bash
idf.py size                 # сводка размеров памяти приложения
idf.py size-components      # вклад по компонентам
idf.py fullclean            # очистка каталога build/ (не удаляет managed_components/)
idf.py -p <PORT> read-flash 0 0x1000000 flash_dump.bin   # полный дамп flash 16 МБ (резервная копия)
```

Полный дамп перед экспериментами — простой способ иметь возможность откатиться к рабочему состоянию платы одним `write_flash`.

---

## 10. Связанные документы

- [PINOUT.md](PINOUT.md) — распределение GPIO и предупреждения по линиям.
- [ARCHITECTURE.md](ARCHITECTURE.md) — архитектура HP + LP-core.
- [LP_CORE.md](LP_CORE.md) — внутреннее устройство LP-core прошивки.
- [SHARED_MEMORY.md](SHARED_MEMORY.md) — IPC и разделяемая память HP ↔ LP.
- Аппаратная часть и заказ платы — в `../Hardware/README.md`.
