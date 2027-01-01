#!/usr/bin/env bash
# Прошивка только приложения (app-flash: HP + встроенный LP binary), без bootloader и SPIFFS.
# Подходит для обновления прошивки на уже прошитой плате. Для ПЕРВОЙ прошивки новой платы
# используйте полный `idf.py -p <PORT> flash` или ./build_flash.sh.
#
# Использование:
#   ./flash_app_only.sh -p /dev/ttyACM0              # указать порт (или --port)
#   ./flash_app_only.sh -p /dev/ttyACM0 --monitor    # после прошивки открыть монитор логов
#   ./flash_app_only.sh -p /dev/ttyACM0 --no-build   # не пересобирать перед прошивкой
#
# Дополнительно можно задать переменную EXPECTED_SERIAL=<USB serial>:
# тогда скрипт проверит, что USB-устройство на порту имеет именно этот serial (защита от прошивки не той платы).

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PORT="${PORT:-/dev/ttyACM0}"
EXPECTED_SERIAL="${EXPECTED_SERIAL:-}"
OPEN_MONITOR=0
DO_BUILD=1

usage() {
    sed -n '2,15p' "$0"
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -p|--port)
            PORT="${2:?-p/--port требует аргумент порта}"
            shift 2
            ;;
        --monitor)
            OPEN_MONITOR=1
            shift
            ;;
        --no-build)
            DO_BUILD=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            # Совместимость с позиционным портом
            PORT="$1"
            shift
            ;;
    esac
done

activate_idf() {
    if command -v idf.py >/dev/null 2>&1; then
        return 0
    fi
    local export_sh=""
    if [[ -n "${IDF_EXPORT:-}" && -f "${IDF_EXPORT}" ]]; then
        export_sh="${IDF_EXPORT}"
    elif [[ -n "${IDF_PATH:-}" && -f "${IDF_PATH}/export.sh" ]]; then
        export_sh="${IDF_PATH}/export.sh"
    elif [[ -f "${HOME}/esp/esp-idf/export.sh" ]]; then
        export_sh="${HOME}/esp/esp-idf/export.sh"
    fi
    if [[ -z "${export_sh}" ]]; then
        echo "Ошибка: окружение ESP-IDF не активировано и export.sh не найден." >&2
        echo "Выполните 'source ~/esp/esp-idf/export.sh' (или путь к ESP-IDF v6.0.1) и повторите запуск." >&2
        exit 1
    fi
    # shellcheck disable=SC1090
    source "${export_sh}" >/dev/null
}

activate_idf
export IDF_TARGET=esp32p4
export IDF_COMPONENT_CHECK_NEW_VERSION=false

if [[ ! -e "$PORT" ]]; then
    echo "Ошибка: порт не существует: $PORT (проверьте ls -l /dev/serial/by-id/ или ls /dev/ttyACM* /dev/ttyUSB*)" >&2
    exit 1
fi

if [[ -n "$EXPECTED_SERIAL" ]]; then
    REAL_PORT="$(readlink -f "$PORT")"
    TTY_BASE="$(basename "$REAL_PORT")"
    SERIAL_FOUND=""
    if command -v udevadm >/dev/null 2>&1; then
        SERIAL_FOUND="$(udevadm info -q property -p "/sys/class/tty/$TTY_BASE" 2>/dev/null | sed -n 's/^ID_SERIAL_SHORT=//p' || true)"
    fi
    if [[ -z "$SERIAL_FOUND" ]]; then
        CUR="$(readlink -f "/sys/class/tty/$TTY_BASE")"
        for _ in 1 2 3 4 5 6; do
            if [[ -f "$CUR/serial" ]]; then
                SERIAL_FOUND="$(cat "$CUR/serial")"
                break
            fi
            CUR="$(dirname "$CUR")"
        done
    fi
    if [[ "$SERIAL_FOUND" != "$EXPECTED_SERIAL" ]]; then
        echo "ОТКАЗ: порт $PORT ($REAL_PORT) имеет serial='$SERIAL_FOUND', ожидался '$EXPECTED_SERIAL'." >&2
        exit 1
    fi
fi

pkill -f "[i]df_monitor" 2>/dev/null || true

cd "$SCRIPT_DIR"
if [[ "$DO_BUILD" -eq 1 ]]; then
    idf.py build
fi
python3 tools/check_lp_memory.py

idf.py -p "$PORT" -b 115200 app-flash

if [[ "$OPEN_MONITOR" -eq 1 ]]; then
    idf.py -p "$PORT" -b 115200 monitor
fi
