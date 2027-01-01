#!/usr/bin/env python3
"""
Аппаратный оркестратор приёмки этапа 5 (MC_CORE_V2=y, MESHOK_MC_STAGE5_AUTOTEST=y).
Проверяет:
  - 24 рестарта HP (esp_restart) в 3 контрольных точках транзакции LP-окна (PEEK_COPIED, STORE_DONE, COMMIT_DONE);
  - итоговую сверку записанных во временном канале сообщений (accepted == stored, без дублей и потерь);
  - реальный DM MeshOK -> LarsonTest с обратным ACK (статус DELIVERED на SD и на компаньоне виден сам DM);
  - NO_ACK после ровно 4 попыток (FAILED + reason=NO_ACK, без бесконечных повторов);
  - честный синхронный отказ сверх wire-лимита текста;
  - T20 отзывчивость mc_core_task во время радио-TX, T22/T25 конкуренцию AXP202/RTC/command mailbox,
    T09 замедление SD 200 мс с выкачкой backlog до пустых курсоров.

Порт HP открывается один раз (dtr/rts=False) и переоткрывается только при реальном SerialException/OSError.
Компаньон открывается с DTR=True. Перед запуском должно быть подтверждение пользователя на эфирные тесты
с подключённым компаньоном LarsonTest.
"""
import argparse
import json
import os
import re
import subprocess
import time
from pathlib import Path

import serial

REPO = Path(__file__).resolve().parents[1]
import sys
sys.path.insert(0, str(REPO / "tools"))
from mc_client_smoke_test import Companion, companion_init_and_find, companion_sync_drain  # noqa: E402

DEFAULT_HP = "/dev/ttyACM0"
DEFAULT_COMP = "/dev/ttyACM1"

EXPECTED_CHECKS = [
    "T12_reboots_3pts_no_loss_no_dup",
    "DM_ACK_DELIVERED_from_LarsonTest",
    "Text_wire_limit_rejected_sync",
    "NO_ACK_finite_4_attempts",
    "T20_core_responsive_during_tx",
    "T22_T25_mailbox_no_busy_err",
    "T09_slow_SD_backlog_lossless",
]


def open_hp(port_path):
    s = serial.Serial()
    s.port = port_path
    s.baudrate = 115200
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    s.dtr = False
    s.rts = False
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default=DEFAULT_HP)
    ap.add_argument("--companion", default=DEFAULT_COMP)
    ap.add_argument("--timeout", type=float, default=1200.0)
    ap.add_argument("--no-flash", action="store_true")
    ap.add_argument("--no-companion-check", action="store_true")
    ap.add_argument("--out-prefix", default=str(REPO / "build/test_results/s5_core_test"))
    args = ap.parse_args()

    subprocess.run(["pkill", "-f", "[i]df_monitor"], check=False)
    if not args.no_flash:
        r = subprocess.run([str(REPO / "flash_app_only.sh"), "--no-build"], cwd=REPO,
                           capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            print("FLASH FAILED:", r.stdout[-2000:], r.stderr[-2000:])
            return 1

    comp = None
    if not args.no_companion_check:
        comp = Companion(args.companion)
        contacts, fur_idx = companion_init_and_find(comp)
        print(f"Companion LarsonTest OK, contacts={len(contacts)} fur_idx={fur_idx}", flush=True)
        companion_sync_drain(comp, max_n=100, timeout_per=3.0)

    # После app-flash USB-JTAG на ESP32-P4 может на 1-2 с исчезнуть и перепоявиться — ждём стабильного by-id пути.
    settle_deadline = time.time() + 20.0
    while time.time() < settle_deadline:
        if os.path.exists(args.port):
            break
        time.sleep(0.2)
    time.sleep(4.0)
    hp = open_hp(args.port)
    out_log = args.out_prefix + ".log"
    out_json = args.out_prefix + ".json"
    Path(out_log).parent.mkdir(parents=True, exist_ok=True)

    line_buf = bytearray()
    raw_all = bytearray()
    lines = []
    pass_checks = {}
    fail_lines = []
    t12_points = 0
    t12_fail_points = 0
    t12_inject_rounds = 0
    t12_inject_ok_sum = 0
    boot_banners = 0
    panics = []
    s5_summary_line = None
    s5_done = False
    done_at = None
    last_byte_ts = time.time()
    t0 = time.time()
    disconnects = 0
    read_errs = 0

    pat_pass = re.compile(r"S5T (\S+)\s+PASS(?:\s+(.*))?")
    pat_fail = re.compile(r"S5T (\S+)\s+FAIL(?:\s+(.*))?")
    pat_summary = re.compile(r"S5_SUMMARY pass=(\d+) fail=(\d+)")

    with open(out_log, "wb") as lf:
        while time.time() - t0 < args.timeout:
            now = time.time()
            if s5_done and done_at is not None and now - done_at > 3.0:
                break
            if not s5_done and now - last_byte_ts > 180.0:
                print("INACTIVITY TIMEOUT (>180s without serial bytes)", flush=True)
                break

            try:
                chunk = hp.read(512)
            except (serial.SerialException, OSError) as e:
                # Переоткрытие USB-JTAG вызывает CHIP_USB_UART_RESET (и роняет LP). Сохраняем fd,
                # переоткрываем ТОЛЬКО если само устройство исчезло из /dev.
                read_errs += 1
                if read_errs <= 3 or read_errs % 50 == 0:
                    print(f"[serial transient read err #{read_errs}] {e}", flush=True)
                if not os.path.exists(os.path.realpath(args.port)) or read_errs > 200:
                    print("[serial] port node vanished — reopening after 2s", flush=True)
                    try:
                        hp.close()
                    except Exception:
                        pass
                    time.sleep(2.0)
                    try:
                        hp = open_hp(args.port)
                    except Exception:
                        pass
                    disconnects += 1
                time.sleep(0.2)
                continue

            if not chunk:
                # Не переоткрываем HP порт по тишине (CHIP_USB_UART_RESET сбрасывает HP/LP).
                continue

            last_byte_ts = time.time()
            lf.write(chunk)
            lf.flush()
            raw_all.extend(chunk)
            line_buf.extend(chunk)
            while b"\n" in line_buf:
                ln, _, rest = line_buf.partition(b"\n")
                line_buf = bytearray(rest)
                text = ln.decode("utf-8", errors="replace").rstrip("\r")
                lines.append(text)
                if "rst:0x" in text or text.startswith("ESP-ROM:"):
                    boot_banners += 1
                if "Guru Meditation" in text or "assert failed" in text or "abort()" in text:
                    panics.append(text)
                if "S5T12_POINT_REACHED" in text:
                    t12_points += 1
                    print(text, flush=True)
                elif "S5T12_FAIL_POINT" in text:
                    t12_fail_points += 1
                    print(text, flush=True)
                elif "S5T12_INJECT" in text:
                    t12_inject_rounds += 1
                    m = re.search(r"inj_ok=(\d+)", text)
                    if m:
                        t12_inject_ok_sum += int(m.group(1))
                m = pat_pass.search(text)
                if m:
                    pass_checks[m.group(1)] = m.group(2) or ""
                    print(f"PASS {m.group(1)} {m.group(2) or ''}", flush=True)
                mf = pat_fail.search(text)
                if mf:
                    fail_lines.append(text)
                    print(f"FAIL {mf.group(1)} {mf.group(2) or ''}", flush=True)
                if pat_summary.search(text):
                    s5_summary_line = text
                    print(text, flush=True)
                if "S5_DONE" in text:
                    s5_done = True
                    done_at = time.time()

    try:
        hp.close()
    except Exception:
        pass

    comp_got_s5_dm = None
    if comp is not None:
        try:
            rx_msgs = companion_sync_drain(comp, max_n=100, timeout_per=3.0)
            _, all_cf = comp.snapshot(0)
            comp_got_s5_dm = any(b"S5 ACK probe" in r for r in rx_msgs) or any(b"S5 ACK probe" in f for f in all_cf)
        except Exception as e:
            print("companion drain error:", e)
        comp.close()

    sum_pass, sum_fail = -1, -1
    if s5_summary_line:
        mm = pat_summary.search(s5_summary_line)
        if mm:
            sum_pass, sum_fail = int(mm.group(1)), int(mm.group(2))

    missing_checks = [n for n in EXPECTED_CHECKS if n not in pass_checks]
    joined = raw_all.decode("utf-8", errors="replace")
    lp_started = len(re.findall(r"LP-core started \(firmware", joined))

    ok = (s5_done and sum_fail == 0 and sum_pass == len(EXPECTED_CHECKS) and
          not missing_checks and not fail_lines and
          t12_points == 24 and t12_fail_points == 0 and t12_inject_rounds >= 24 and
          not panics and (comp_got_s5_dm is True))

    summary = {
        "duration_s": round(time.time() - t0, 1),
        "s5_done": s5_done,
        "summary_line": s5_summary_line,
        "summary_pass": sum_pass,
        "summary_fail": sum_fail,
        "pass_checks": pass_checks,
        "missing_checks": missing_checks,
        "fail_lines": fail_lines,
        "t12_points": t12_points,
        "t12_fail_points": t12_fail_points,
        "t12_inject_rounds": t12_inject_rounds,
        "t12_inject_ok_sum": t12_inject_ok_sum,
        "boot_banner_markers": boot_banners,
        "lp_started_count": lp_started,
        "panics": panics[:10],
        "serial_disconnects_reopened": disconnects, "serial_read_errors": read_errs,
        "companion_got_s5_dm": comp_got_s5_dm,
        "ok": ok,
    }
    with open(out_json, "w") as f:
        json.dump(summary, f, ensure_ascii=False, indent=2)
    print(json.dumps(summary, ensure_ascii=False, indent=2), flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
