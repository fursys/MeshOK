#!/usr/bin/env bash
# Полная сборка и полная прошивка (bootloader + таблица разделов + приложение + SPIFFS).
# Использование:
#   ./build_flash.sh [PORT]          # по умолчанию /dev/ttyACM0 (или переменная PORT)
# Примечание: полный flash перезаписывает SPIFFS (0x720000), но не стирает NVS.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PORT="${1:-${PORT:-/dev/ttyACM0}}"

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
cd "$SCRIPT_DIR"

# Остановить только idf_monitor, чтобы порт не был занят (скобки защищают от самоубийства shell).
pkill -f "[i]df_monitor" 2>/dev/null || true

idf.py build
python3 tools/check_lp_memory.py

echo "[build_flash] Полная прошивка порта ${PORT} (включая SPIFFS)..."
if ! idf.py -p "$PORT" -b 115200 flash; then
    echo "[build_flash] Полный flash завершился ошибкой (возможно, сброс USB-JTAG), пробую app-flash..." >&2
    idf.py -p "$PORT" -b 115200 app-flash
fi
