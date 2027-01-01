# MeshOK — LoRa/mesh-терминал на ESP32-P4 (MeshCore + LP-core)

> **ВНИМАНИЕ! Данный проект на 80% создан с помощью ИИ агентов! Если, по какой-то причине, Вы не готовы работать с кодом созданным ИИ агентами, то не используйте данный проект. Если Вы продолжаете работу с проектом, то рекомендую Вам также использовать ИИ агентов для написания и редактирования кода.**

Портативный автономный терминал mesh-сети **MeshCore** на базе модуля **ESP32-P4** (`JC-ESP32P4-M3`). Основная идея проекта — **непрерывный приём LoRa-сообщений во время сна основного процессора**: пока HP-core ESP32-P4 с дисплеем и UI находится в Deep Sleep, энергоэффективное ядро **LP-core (ULP RISC-V)** принимает пакеты SX1262, фильтрует их, отправляет ACK и складывает сообщения в FRAM, пробуждая HP только при необходимости.

## About (English)

**MeshOK** is a portable LoRa mesh terminal running a **MeshCore**-compatible client on an **ESP32-P4** custom carrier board (module `JC-ESP32P4-M3` with ESP32-P4 + ESP32-C6 inside). It uses a dual-core approach: the main HP core runs an LVGL 8.4 GUI at 480×800 (MIPI-DSI `ST7701`, touch `GT911`) while an ultra-low-power RISC-V **LP-core** handles LoRa RX filtering, ACKs and FRAM buffering during deep sleep.

- **Firmware build (self-contained repo):** requires strictly **ESP-IDF v6.0.1** (`target = esp32p4`). External dependencies are fetched automatically from the Espressif Component Registry into `managed_components/` (pinned with `==` and `dependencies.lock`); only the board's custom BSP lives inside `third_party/`.
- **Quick build & flash:**
  ```bash
  source ~/esp/esp-idf/export.sh
  export IDF_TARGET=esp32p4 IDF_COMPONENT_CHECK_NEW_VERSION=false
  idf.py build
  idf.py -p <PORT> -b 115200 flash        # first flash on a new board (incl. SPIFFS)
  idf.py -p <PORT> -b 115200 app-flash    # subsequent app-only updates
  idf.py -p <PORT> monitor                # logs, exit with Ctrl+]
  ```
- **Hardware replication:** KiCad 9 schematic/PCB, PDF schematic, Gerber zip, BOM and case STLs are in [`Hardware/`](Hardware/README.md).
- **Donor parts:** base components are obtained by fully disassembling the Guition **JC4880P443C-I-W** module (sold on AliExpress — e.g. [this listing](https://aliexpress.ru/item/1005009621821443.html) — and Ozon by Guition Store and other sellers).
- Full build, configuration and flashing guide (in Russian): [`doc/BUILD_AND_FLASH.md`](doc/BUILD_AND_FLASH.md).

---

## 1. Что внутри устройства

- **Процессорная платформа:** модуль `JC-ESP32P4-M3` — ESP32-P4 (HP-core 360 МГц + ULP RISC-V LP-core) + ESP32-C6 внутри модуля. Flash 16 МБ, PSRAM.
- **Экран и ввод:** MIPI-DSI дисплей **ST7701 480×800** (кастомная таблица инициализации под конкретную панель и тайминги 34 МГц), тачскрин **GT911** (I²C), графический интерфейс **LVGL 8.4** на **ESP-Brookesia 0.4.2** (тема/стили под 480×800).
- **Радиоканал LoRa:** модуль Heltec **HT-RA62** (чип SX1262) на общей LP SPI. Параметры по умолчанию (регион EU): частота **868,731 МГц**, SF7, BW **62,5 кГц**, CR **4/7**, мощность TX **22 dBm** (настраиваются в прошивке/NVS).
- **Протокол и сеть:** клиент MeshCore (каналы, личные сообщения, контакты, пути/маршрутизация, регионы и retention), шифрование Ed25519/AES/SHA-256/HMAC. Радиопараметры по умолчанию настраиваются под свою сеть в коде/NVS.
- **Автономный приём во сне (LP-core):**
  - фильтрация пакетов, дедупликация, отправка ACK без пробуждения HP;
  - трёхуровневая буферизация сообщений: RAM LP → внешняя **FRAM MB85RS2MT (256 КБ)** → слив на **microSD** при заполнении или пробуждении HP;
  - ACL контактов (индекс на 512 контактов) и контроль целостности стека LP-core.
- **Хранение и питание:** история и данные на microSD (питание SD через внутренний `ESP_LDO_VO4` самого P4 с отключением во сне), PMIC **AXP202** (зарядка, телеметрия батареи и питания, управление линиями LDO, IRQ), RTC **DS3231M** с резервной батарейкой и 1 Гц `SQW` для точного времени без I²C во сне, режим **headless** обслуживания при срочных событиях, электронный звук через buzzer.
- **Wi-Fi / Bluetooth:** в текущей стабильной конфигурации **отключены** — ESP32-C6 внутри модуля удерживается в аппаратном сбросе (`GPIO54=0` + внешний pull-down `R21` на плате) для минимального энергопотребления и изоляции линии FRAM. На экране статус-бара отображается уровень батареи в процентах и иконка заряда (напряжение в мВ доступно в настройках питания Settings → Power Management).

---

## 2. Аппаратная часть (плата и корпус)

<table>
  <tr>
    <td align="center"><img src="Hardware/images/1.jpg" alt="MeshOK — рабочий стол" width="280"><br>Рабочий стол ESP-Brookesia</td>
    <td align="center"><img src="Hardware/images/3.jpg" alt="MeshOK — список каналов" width="280"><br>Каналы MeshCore</td>
    <td align="center"><img src="Hardware/images/4.jpg" alt="MeshOK — чат MeshCore" width="280"><br>Чат MeshCore</td>
  </tr>
</table>

### Базовые компоненты из готового модуля

Устройство собирается из компонентов, которые были получены из модуля **JC4880P443C-I-W** путём его полной разборки.

Модуль можно купить на **Ozon** или **AliExpress** в магазине **Guition Store** или у других продавцов. Пример ссылки: <https://aliexpress.ru/item/1005009621821443.html>

Вся документация для повторения «железа» находится в каталоге [`Hardware/`](Hardware/README.md):

- [Инструкция по железу и списку компонентов (`Hardware/README.md`)](Hardware/README.md) — что купить, разъёмы, распиновка модуля, критичные аппаратные правила.
- [PDF схемы несущей платы](Hardware/Schematic/MeshOK_ESP32-P4_Schematic.pdf) (лист A2, читается без KiCad).
- [Проект KiCad 9](Hardware/Schematic/KiCad/MeshOK_ESP32-P4.kicad_pro) + [нативные библиотеки](Hardware/Schematic/KiCadLibs/) с относительными путями (`sym-lib-table` / `fp-lib-table`).
- [Gerber-архив для фабрики (`MeshOK_ESP32-P4_gerber.zip`)](Hardware/Production/MeshOK_ESP32-P4_gerber.zip) — 2 слоя меди, толщина 1,6 мм.
- [Спецификация компонентов `BOM.csv`](Hardware/Production/BOM.csv) и [координаты монтажа `positions.csv`](Hardware/Production/positions.csv).
- Исходник корпуса для FreeCAD и STL для 3D-печати (`Hardware/Case3D/`), листы внутренней схемы модуля (`Hardware/Schematic/ESP_module/`).

---

## 3. Сборка прошивки — быстрый старт

Репозиторий **полностью самодостаточен**: внешние папки и патчи библиотек скачивать/класть рядом не нужно.

### Требования
- Linux и **ESP-IDF строго v6.0.1** (проверено с `target=esp32p4`).
- Установка IDF: `git clone -b v6.0.1 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf && cd ~/esp/esp-idf && ./install.sh esp32p4`.

### Команды
```bash
# 1. Активировать окружение ESP-IDF v6.0.1
source ~/esp/esp-idf/export.sh
export IDF_TARGET=esp32p4
export IDF_COMPONENT_CHECK_NEW_VERSION=false

# 2. Перейти в клон репозитория и собрать прошивку
cd <путь_к>/MeshOK
idf.py reconfigure
idf.py build

# Проверка бюджета LP RAM и запаса стека LP-core (рекомендуется)
python3 tools/check_lp_memory.py

# 3. Первая прошивка НОВОЙ платы — полная (bootloader + разделы + app + SPIFFS)
# <PORT> — ваш USB-порт, например /dev/ttyACM0 или стабильный /dev/serial/by-id/usb-...
idf.py -p <PORT> -b 115200 flash

# Последующие обновления — только приложение (не перезаписывает SPIFFS)
idf.py -p <PORT> -b 115200 app-flash

# Логи (выход — Ctrl+])
idf.py -p <PORT> monitor
```

Готовые скрипты (не требуют правки путей под ваш компьютер, ищут активированный `idf.py` или `export.sh`):
- `./build_flash.sh [PORT]` — сборка, проверка LP RAM и полная прошивка (перезаписывает SPIFFS).
- `./flash_app_only.sh -p <PORT> [--monitor]` — обновление только приложения (с защитой `EXPECTED_SERIAL`, если её включить переменной окружения).
- `./monitor.sh [PORT]` — открыть монитор логов.

Подробная инструкция, описание разделов flash (`partitions.csv`), нюансов USB-JTAG, host-тестов (`tests/host`) и параметров `menuconfig` — в [doc/BUILD_AND_FLASH.md](doc/BUILD_AND_FLASH.md).

### Как устроены зависимости сборки
- Версии registry-пакетов зафиксированы через `==` в `main/idf_component.yml` и в `dependencies.lock` и при сборке скачиваются менеджером компонентов в `managed_components/` (не отслеживается git'ом):
  - `lvgl/lvgl` **8.4.0**, `espressif/esp_lvgl_port` **2.7.2**;
  - `espressif/esp-brookesia` **0.4.2** (последняя линейка под LVGL 8; стили экрана `480_800` перенесены в `main/stylesheets_480_800/` внутри нашего проекта, поэтому сама библиотека используется неизменной);
  - `espressif/esp_lcd_st7701` **2.0.3** (официальный драйвер с поддержкой ESP-IDF 6; своя таблица инициализации панели из 39 команд и задержка аппаратного сброса 120 мс передаются драйверу через штатное `vendor_config` из нашего BSP — код драйвера тоже не меняется).
- Кастомный BSP нашей платы хранится в репозитории в `third_party/esp_components/espressif__esp32_p4_function_ev_board/` (на базе BSP ESP32-P4 Function EV Board: перераспределены GPIO, убран неиспользуемый аудиокодек ES8311, добавлены ST7701 480×800, MOSFET питания дисплея и питание SD через `ESP_LDO_VO4`).

---

## 4. Важные ограничения и предостережения

1. **ESP-IDF только v6.0.1** и **LVGL 8.4** (`8.4.0`). Не подключайте LVGL 9 — API и шрифты проекта рассчитаны на LVGL 8.
2. **`CONFIG_ULP_COPROC_RESERVE_MEM=30912` и `CONFIG_LV_USE_LARGE_COORD=y` не менять без пересчёта LP RAM.** При снижении запаса стека LP ниже `1536` Б проверка `tools/check_lp_memory.py` не пройдёт (при правках LP-кода проверяйте запас каждый раз).
3. **GPS и стендовый UART-дебаг LP на одних пинах (`GPIO10`/`GPIO11`):**
   - по умолчанию включён `CONFIG_MESHOK_LP_UART_DBG_CMD=y` — профиль для подключения FTDI-адаптера к LP UART;
   - **если у вас подключён и запитан GPS (`ATGM336H`), собирайте с `CONFIG_MESHOK_LP_UART_DBG_CMD=n`** в `menuconfig`, иначе ASCII-цифры из NMEA-строк GPS будут вызывать ложные команды сна/пробуждения LP-core. Подробнее в [PINOUT.md](doc/PINOUT.md).
4. **Первая прошивка платы — `flash`, а не `app-flash`.** На чистой флеш-памяти нужен загрузчик, таблица разделов и SPIFFS-раздел. Не выполняйте `erase-flash` на устройстве без необходимости — это стирает NVS и ключи идентичности MeshCore.
5. **Питание и переделки PMIC:** управление регистрами AXP202 требует аккуратности (`DCDC3` питает сам P4 — его отключение гасит плату). Перед повторением проекта внимательно прочитайте раздел «Критичные особенности» в [Hardware/README.md](Hardware/README.md) и [PINOUT.md](doc/PINOUT.md).

---

## 5. Структура репозитория

```text
.
├── CMakeLists.txt, idf_component.yml, dependencies.lock, sdkconfig.defaults
├── partitions.csv, pins_config.h, LICENSE, NOTICE, README.md
├── main/                         # Прошивка HP (main.cpp, meshcore/, LP gateway, хранилище SD, сон),
│   ├── lp_core/                  # прошивка LP-core (ULP RISC-V) и встроенные шрифты LVGL
│   └── stylesheets_480_800/      # заголовки стиля ESP-Brookesia под экран 480x800
├── components/
│   ├── apps/                     # приложения MeshCore UI, Settings, Calculator
│   ├── board_config/             # конфигурация пинов платы
│   └── ed25519/                  # криптография Ed25519 / SHA-512
├── common_components/bsp_extra/  # дополнения к BSP платы
├── third_party/esp_components/   # единственный сторонний/локальный пакет в git — наш кастомный BSP платы
├── Hardware/                     # KiCad схема+PCB, библиотеки, PDF, Gerber, BOM, STL корпуса, README
├── doc/                          # техническая и аппаратная документация (индекс: doc/README.md)
├── tests/host/                   # host-тесты ядра MeshCore, стораджа и протокола (запускаются на ПК)
├── tools/                        # проверки сборки (LP RAM, границы модулей), отладка и логгеры
└── spiffs/                       # исходные файлы раздела SPIFFS (изначально пустой раздел)
```

---

## 6. Документация

- Полный указатель документов: [doc/README.md](doc/README.md).
- Сборка и прошивка: [doc/BUILD_AND_FLASH.md](doc/BUILD_AND_FLASH.md).
- Аппаратная распиновка GPIO: [doc/PINOUT.md](doc/PINOUT.md).
- Архитектура HP + LP: [doc/ARCHITECTURE.md](doc/ARCHITECTURE.md), [doc/LP_CORE.md](doc/LP_CORE.md), [doc/SHARED_MEMORY.md](doc/SHARED_MEMORY.md), [doc/FRAM.md](doc/FRAM.md), [doc/MESSAGE_FLOW.md](doc/MESSAGE_FLOW.md).
- Замеры потребления и автономности: [doc/power_measurement_report.md](doc/power_measurement_report.md).

---

## 7. Лицензия и сторонние компоненты

Собственный код и файлы проекта MeshOK распространяются под лицензией **Apache License, Version 2.0** — см. файлы [`LICENSE`](LICENSE) и [`NOTICE`](NOTICE) (Copyright © 2026 Sergey Kuksenko). Оригинальные заголовки copyright и файлы лицензий сторонних компонентов внутри их каталогов сохранены и не изменяются.

Сторонние проекты, используемые в сборке:

| Компонент | Источник | Лицензия | Как подключается |
|-----------|----------|----------|------------------|
| ESP-IDF | [espressif/esp-idf](https://github.com/espressif/esp-idf) | Apache-2.0 | Устанавливается отдельно (строго v6.0.1) |
| LVGL | [lvgl/lvgl](https://github.com/lvgl/lvgl) | MIT | Реестр компонентов → `managed_components/` (`8.4.0`) |
| ESP-Brookesia | [espressif/esp-brookesia](https://github.com/espressif/esp-brookesia) | Apache-2.0 | Реестр → `managed_components/` (`0.4.2`, неизменный; 7 заголовков стиля в `main/stylesheets_480_800/` адаптированы под 480×800) |
| Драйвер `esp_lcd_st7701` | [esp-bsp / `esp_lcd_st7701`](https://components.espressif.com/components/espressif/esp_lcd_st7701) | Apache-2.0 | Реестр → `managed_components/` (`2.0.3`, неизменный) |
| `esp_lvgl_port`, `esp_lcd_touch`, `esp_lcd_touch_gt911`, `espressif/usb`, `cmake_utilities` | Espressif (`esp-bsp` и др.) | Apache-2.0 | Реестр → `managed_components/` (версии зафиксированы в `dependencies.lock`) |
| BSP платы | производная от [Espressif `esp-bsp` `esp32_p4_function_ev_board`](https://github.com/espressif/esp-bsp/tree/master/bsp/esp32_p4_function_ev_board) | Apache-2.0 (см. `third_party/.../LICENSE`) | Внутри репо: `third_party/esp_components/espressif__esp32_p4_function_ev_board/`, модифицирована под плату MeshOK |
| Ed25519 / SHA-512 | [orlp/ed25519](https://github.com/orlp/ed25519) (Nightcracker) и LibTomCrypt (Tom St Denis) | Публичное достояние / permissive (нотисы в заголовках файлов) | `components/ed25519/` в репо |
| Протокол MeshCore | [meshcore-dev/MeshCore](https://github.com/meshcore-dev/MeshCore) | MIT | Протокольная совместимость клиента MeshOK с сетью MeshCore |

Ссылки на официальные даташиты микросхем — в разделе 7 файла [Hardware/README.md](Hardware/README.md).
