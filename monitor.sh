#!/usr/bin/env bash
# Монитор логов ESP-IDF: ./monitor.sh [PORT] (по умолчанию /dev/ttyACM0, выход — Ctrl+])
set -euo pipefail

if ! command -v idf.py >/dev/null 2>&1; then
    if [[ -n "${IDF_EXPORT:-}" && -f "${IDF_EXPORT}" ]]; then
        # shellcheck disable=SC1090
        source "${IDF_EXPORT}" >/dev/null
    elif [[ -n "${IDF_PATH:-}" && -f "${IDF_PATH}/export.sh" ]]; then
        # shellcheck disable=SC1090
        source "${IDF_PATH}/export.sh" >/dev/null
    elif [[ -f "${HOME}/esp/esp-idf/export.sh" ]]; then
        # shellcheck disable=SC1090
        source "${HOME}/esp/esp-idf/export.sh" >/dev/null
    else
        echo "Ошибка: idf.py не найден. Активируйте ESP-IDF: source ~/esp/esp-idf/export.sh" >&2
        exit 1
    fi
fi

exec idf.py -p "${1:-${PORT:-/dev/ttyACM0}}" monitor
