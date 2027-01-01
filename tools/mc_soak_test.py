#!/usr/bin/env python3
"""
Soak-логгер/анализатор лога HP ESP32-P4 для этапов реструктуризации (этап 0 шаг 5).

Возможности:
  - читает serial целевой ESP32-P4 по стабильному пути by-id (по умолчанию — цель, не компаньон);
  - сохраняет timestamped лог в <out-dir>/soak_<timestamp>.log и пишет summary.json;
  - ловит Guru Meditation, panic, Task watchdog, Brownout и строки сброса ROM `rst:0x...`;
  - разбирает строки `MC-DIAG {...}` в JSON и сохраняет последний снимок и историю метрик;
  - корректно завершается по Ctrl+C, SIGTERM или появлению --stop-file.

ВАЖНО про deep sleep: при входе HP в deep sleep USB-JTAG (ttyACM*) отключается от хоста.
Открытие порта USB-JTAG на ESP32-P4 вызывает `CHIP_USB_UART_RESET`. Поэтому по умолчанию
скрипт при пропаже USB лишь фиксирует отсоединение и НЕ переоткрывает порт сам; переоткрытие
на новом подключении выполняется только с явным флагом `--reconnect-on-usb` (пользователь
согласует, что повторное открытие может сбросить HP).

Python: системный python3 или python3 (нужен модуль pyserial: python3 -m pip install pyserial).
"""

import argparse
import json
import os
import re
import signal
import sys
import time
from datetime import datetime

try:
    import serial
except ImportError:
    print('Ошибка: модуль pyserial не установлен в текущем python. Используйте python3', file=sys.stderr)
    sys.exit(2)

DEFAULT_TARGET = '/dev/ttyACM0'
RE_CRASH = re.compile(r'Guru Meditation|panic|Panic|Task watchdog|TWDT|Brownout|brownout')
RE_RST = re.compile(r'\brst:0x[0-9a-fA-F]+')


def main() -> int:
    ap = argparse.ArgumentParser(description='MeshOK soak serial logger and analyzer')
    ap.add_argument('-p', '--port', default=DEFAULT_TARGET, help='by-id порт цели (по умолчанию целевая ESP32-P4)')
    ap.add_argument('-b', '--baud', type=int, default=115200)
    ap.add_argument('--duration', type=float, default=0, help='Секунды работы (0 = до Ctrl+C или stop-file)')
    ap.add_argument('--out-dir', default='build/test_results')
    ap.add_argument('--stop-file', default='', help='Файл-флаг остановки')
    ap.add_argument('--reconnect-on-usb', action='store_true', help='Переоткрывать порт после USB detach (может сбросить HP!)')
    ap.add_argument('--reset-on-open', action='store_true', help='Разрешить аппаратный сброс HP при открытии порта (по умолчанию НЕТ)')
    args = ap.parse_args()

    if 'by-id' not in args.port and not args.port.startswith('/dev/serial/by-id/'):
        print('Предупреждение: порт не является путём by-id — убедитесь, что это целевая ESP32-P4.', file=sys.stderr)

    os.makedirs(args.out_dir, exist_ok=True)
    ts = datetime.now().strftime('%Y%m%d_%H%M%S')
    log_path = os.path.join(args.out_dir, f'soak_{ts}.log')
    sum_path = os.path.join(args.out_dir, f'soak_{ts}_summary.json')

    stats = {
        'port': args.port,
        'log_file': os.path.abspath(log_path),
        'started_at': datetime.now().isoformat(),
        'duration_requested_s': args.duration,
        'wall_duration_s': 0.0,
        'bytes_read': 0,
        'lines_total': 0,
        'crash_matches': [],
        'crash_count': 0,
        'rom_reset_lines': 0,
        'usb_disconnects': 0,
        'usb_reopens': 0,
        'mc_diag_count': 0,
        'last_mc_diag': None,
        'mc_diag_samples': [],
        'stop_reason': '',
    }
    max_diag_samples = 10000

    stop_requested = {'flag': False}
    def on_sig(sig, frame):
        stop_requested['flag'] = True
    signal.signal(signal.SIGINT, on_sig)
    signal.signal(signal.SIGTERM, on_sig)

    ser = None
    def close_ser():
        nonlocal ser
        if ser is not None:
            try: ser.close()
            except Exception: pass
            ser = None

    def open_port_once():
        s = serial.Serial()
        s.port = args.port
        s.baudrate = args.baud
        s.timeout = 0.2
        if not args.reset_on_open:
            # Пытаемся открыть без импульсов DTR/RTS (на USB-JTAG само open может сбросить HP — отсюда предупреждение выше)
            s.dtr = False
            s.rts = False
        s.open()
        if not args.reset_on_open:
            s.dtr = False
            s.rts = False
        return s

    ser = open_port_once()
    t_start = time.monotonic()
    line_buf = bytearray()
    next_diag_save = t_start + 60.0

    with open(log_path, 'w', buffering=1) as lf:
        lf.write(f"# soak start {stats['started_at']} port={args.port}\n")
        while not stop_requested['flag']:
            if args.stop_file and os.path.exists(args.stop_file):
                stats['stop_reason'] = 'stop_file'
                break
            if args.duration > 0 and (time.monotonic() - t_start) >= args.duration:
                stats['stop_reason'] = 'duration'
                break
            now = time.monotonic()
            if ser is None:
                if args.reconnect_on_usb and os.path.exists(args.port):
                    try:
                        ser = open_port_once()
                        stats['usb_reopens'] += 1
                        lf.write(f"[{datetime.now().isoformat()}] [MONITOR] reopened port {args.port}\n")
                    except Exception as e:
                        time.sleep(0.5)
                else:
                    time.sleep(0.2)
                    continue

            try:
                data = ser.read(4096)
            except Exception as e:
                stats['usb_disconnects'] += 1
                msg = f"[{datetime.now().isoformat()}] [MONITOR] serial disconnected/lost: {e} (usb_disconnects={stats['usb_disconnects']})\n"
                lf.write(msg)
                print(msg.rstrip(), flush=True)
                close_ser()
                if not args.reconnect_on_usb:
                    stats['stop_reason'] = 'usb_lost_no_reconnect_flag'
                    # Ждём появления порта без его открытия, чтобы не сбрасывать HP молча
                    while time.monotonic() - t_start >= 0 and not stop_requested['flag']:
                        if args.stop_file and os.path.exists(args.stop_file):
                            break
                        if args.duration > 0 and (time.monotonic() - t_start) >= args.duration:
                            break
                        time.sleep(1.0)
                        # Завершаем скрипт: дальнейшее чтение без переоткрытия невозможно
                        break
                continue

            if data:
                stats['bytes_read'] += len(data)
                ts_prefix = f"[{datetime.now().strftime('%H:%M:%S.%f')[:-3]}] "
                line_buf.extend(data)
                while b'\n' in line_buf:
                    raw_line, _, rest = bytes(line_buf).partition(b'\n')
                    line_buf = bytearray(rest)
                    text = raw_line.decode('utf-8', errors='replace').rstrip('\r')
                    out_line = ts_prefix + text
                    lf.write(out_line + '\n')
                    stats['lines_total'] += 1
                    if RE_CRASH.search(text):
                        stats['crash_count'] += 1
                        if len(stats['crash_matches']) < 200:
                            stats['crash_matches'].append(out_line[:300])
                    if RE_RST.search(text):
                        stats['rom_reset_lines'] += 1
                    idx = text.find('MC-DIAG ')
                    if idx >= 0:
                        js = text[idx + len('MC-DIAG '):].strip()
                        try:
                            obj = json.loads(js)
                            stats['mc_diag_count'] += 1
                            stats['last_mc_diag'] = obj
                            if len(stats['mc_diag_samples']) < max_diag_samples and now >= next_diag_save:
                                stats['mc_diag_samples'].append(obj)
                                next_diag_save = now + 60.0
                        except Exception:
                            pass

    close_ser()
    stats['wall_duration_s'] = round(time.monotonic() - t_start, 3)
    if not stats['stop_reason']:
        stats['stop_reason'] = 'signal'
    stats['finished_at'] = datetime.now().isoformat()
    with open(sum_path, 'w') as sf:
        json.dump(stats, sf, ensure_ascii=False, indent=2)
    print(json.dumps({k: stats[k] for k in ('wall_duration_s', 'lines_total', 'bytes_read', 'crash_count', 'rom_reset_lines', 'mc_diag_count', 'stop_reason')}, ensure_ascii=False), flush=True)
    print(f'Сводка: {sum_path}', flush=True)
    return 1 if stats['crash_count'] else 0


if __name__ == '__main__':
    sys.exit(main())
