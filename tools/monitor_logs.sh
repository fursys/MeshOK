#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"
DEFAULT_ELF="$REPO_ROOT/build/esp_brookesia_demo.elf"
DEFAULT_BAUD=115200
DEFAULT_IDF_PATH="${IDF_PATH:-${HOME}/esp/esp-idf}"

PORT=""
BAUD="$DEFAULT_BAUD"
MODE="raw"
USE_STRINGS=0
ELF_PATH="$DEFAULT_ELF"
IDF_PATH_VALUE="$DEFAULT_IDF_PATH"

usage() {
    cat <<'EOF'
Usage: tools/monitor_logs.sh [options]

Options:
  -p, --port PORT       Serial port (/dev/ttyACM0, /dev/ttyUSB0, ...)
  -b, --baud BAUD       Baud rate (default: 115200)
      --idf             Use ESP-IDF monitor with the project ELF
      --raw             Use raw serial monitor with auto-reconnect (default)
      --strings         Filter raw output through strings -n 4
      --elf PATH        ELF file for --idf mode
      --idf-path PATH   ESP-IDF path for --idf mode
  -h, --help            Show this help

Examples:
  tools/monitor_logs.sh
  tools/monitor_logs.sh --strings
  tools/monitor_logs.sh -p /dev/ttyACM0 --idf
EOF
}

log() {
    printf '[monitor] %s\n' "$*"
}

find_port() {
    local candidates=(/dev/ttyACM* /dev/ttyUSB*)
    local dev
    for dev in "${candidates[@]}"; do
        if [[ -e "$dev" ]]; then
            printf '%s\n' "$dev"
            return 0
        fi
    done
    return 1
}

wait_for_port() {
    local detected
    while true; do
        if [[ -n "$PORT" ]]; then
            if [[ -e "$PORT" ]]; then
                printf '%s\n' "$PORT"
                return 0
            fi
        else
            if detected="$(find_port 2>/dev/null)"; then
                PORT="$detected"
                printf '%s\n' "$PORT"
                return 0
            fi
        fi
        log "Waiting for serial port..."
        sleep 1
    done
}

run_raw_monitor() {
    local current_port
    while true; do
        current_port="$(wait_for_port)"
        log "Opening $current_port at ${BAUD} baud"
        stty -F "$current_port" raw "$BAUD" -echo -echoe -echok -echoctl -echoke || true
        set +e
        if [[ "$USE_STRINGS" -eq 1 ]]; then
            stdbuf -o0 cat "$current_port" | stdbuf -o0 strings -n 4
        else
            stdbuf -o0 cat "$current_port"
        fi
        local status=$?
        set -e
        log "Serial stream stopped (exit=$status). Reconnecting..."
        sleep 1
    done
}

run_idf_monitor() {
    local current_port
    current_port="$(wait_for_port)"

    if [[ ! -f "$ELF_PATH" ]]; then
        log "ELF not found: $ELF_PATH"
        exit 1
    fi
    if [[ ! -f "$IDF_PATH_VALUE/tools/idf_monitor.py" ]]; then
        log "idf_monitor.py not found under: $IDF_PATH_VALUE"
        exit 1
    fi

    log "Starting ESP-IDF monitor on $current_port"
    exec python3 "$IDF_PATH_VALUE/tools/idf_monitor.py" \
        -p "$current_port" \
        -b "$BAUD" \
        --toolchain-prefix riscv32-esp-elf- \
        "$ELF_PATH"
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -p|--port)
            PORT="$2"
            shift 2
            ;;
        -b|--baud)
            BAUD="$2"
            shift 2
            ;;
        --idf)
            MODE="idf"
            shift
            ;;
        --raw)
            MODE="raw"
            shift
            ;;
        --strings)
            USE_STRINGS=1
            shift
            ;;
        --elf)
            ELF_PATH="$2"
            shift 2
            ;;
        --idf-path)
            IDF_PATH_VALUE="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            log "Unknown option: $1"
            usage
            exit 1
            ;;
    esac
done

trap 'log "Stopped"; exit 0' INT TERM

if [[ "$MODE" == "idf" ]]; then
    run_idf_monitor
else
    run_raw_monitor
fi
